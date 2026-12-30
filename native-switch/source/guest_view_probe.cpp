#include "rr3/jni_bridge.hpp"
#include "rr3/bionic_misc_shims.hpp"
#include "rr3/guest_filesystem.hpp"
#include "rr3/guest_teardown_repair.hpp"
#include "rr3/fmod_shim.hpp"
#include "rr3/fmod_audio_stub.hpp"
#include "rr3/symbol_resolver.hpp"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <switch.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "rr3/elf_preflight.hpp"
#include "rr3/boot_splash.hpp"
#include "rr3/cas_sharpen.hpp"
#include "rr3/guest_currency.hpp"
#include "rr3/live_dash_hud.hpp"
#include "rr3/timetrial_mode.hpp"
#include "rr3/switch_platform.hpp"
#include "rr3/guest_res_probe.hpp"
#include "rr3/rr3_deinfo_probe.hpp"
#include "rr3/gfx_backend.hpp"
#include "rr3/guest_input.hpp"
#include "rr3/guest_view_trace.hpp"
#include "rr3/pthread_bridge.hpp"
#include "rr3/diagnostic_census.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/tls_probe.hpp"

// The framebuffer capture. It lives in its own translation unit
// (guest_frame_capture.cpp) so that this file's layout barely moves: the
// first version of the capture was written inline here, and the next
// three Eeden runs died 42-55 s in -- earlier than any run with the
// previous binary -- even though the capture never executed in them.
#include "rr3/guest_frame_capture.hpp"
#include "rr3/glove_detector.hpp"
#include "rr3/guest_touch.hpp"
#include "rr3/race_state_probe.hpp"
#include "rr3/race_metrics_probe.hpp"
#include "rr3/ui_tap.hpp"
#include "rr3/ui_target.hpp"
#include "rr3/ui_control_probe.hpp"

// The deferred-callback pump (jni_compat/classes/cloudcell_defer.cpp). It is
// called on the thread that runs the guest's per-frame callbacks, bracketing
// each one, because on Android the replies these stubs owe the engine arrive
// from the UI thread through GLView.queueEvent - never inside the call that
// raised them. Draining around the view callbacks is the host equivalent of
// that queueEvent drain.
//
// Header comment aside, nothing in the tree called this until now.
#include "jni_compat/classes/cloudcell_defer.h"

namespace rr3 {

// Whether the host frame loop calls the guest's onViewRenderJNI every frame.
// Defined here because the frame-loop-driver log line prints it, and that call
// site sits ~500 lines below where the switch is otherwise used.
//
// HISTORY, because a negative result I believed for a day turned out to be a
// CONFOUNDED one, and that is the part worth keeping.
//
//   2026-10-04  set to 0: per-frame re-entry never returned, run never got past
//                CloudCell ordinal 686.
//   2026-10-11  set to 1, then BACK to 0 after gui4/gui5 reproduced the wedge
//                (frames 24000 -> 10, threads 6 -> 1, imports 28541 -> 385).
//                I wrote that up as "per-frame re-entry destroys the guest's
//                threads" and treated gui4 as the refutation.
//
//   2026-10-11  ...that conclusion is RETRACTED. gui4 and gui5 both ran
//                backend=mesa WITHOUT nofb=1 -- the configuration later shown to
//                wedge on its own, because nativeUiInit()'s framebufferCreate
//                on the default NWindow poisons it and Mesa's eglInitialize
//                never recovers. mesa2 added nofb=1 and the EGL ladder
//                completed. So both "refutations" were measuring the framebuffer
//                bug, not this switch. The switch was never tested on a working
//                backend at all.
//
//                gui4's own guest log is the tell. Its last words are
//                    Bad config. Corrupted JSON config: unexpected end of input
//                    START / RESUME / startMusic disabled during download
//                The guest never reached the GUI load stage around ordinal 900
//                that healthy runs reach. It died at STARTUP, long before any
//                rendering could be re-entered.
//
// So it is 1 again, now on the CORRECT base (backend=mesa + nofb=1). The guest
// draws only 6 four-vertex triangle strips per run with splashExit pinned at 0,
// and it has no Choreographer at all (a scan for Looper, Handler,
// MessageQueue, SurfaceHolder, GLSurfaceView, onDrawFrame and postDelayed
// returns ZERO hits), so the host driving the draw entry per frame is exactly
// what it is missing.
//
// Acceptance, fixed before running:
//   draws climbs past 6 AND lit > 0  -> the black screen was never a rendering
//                                      problem; the guest simply was never asked
//   wedge again (frames ~10, threads 1) -> the switch really is fatal, and the
//                                      original 2026-10-04 conclusion finally
//                                      holds on an unconfounded measurement
//
// Read `draws` only: calls/frame is the host's own glGetError and says nothing
// about the guest. And read `flr=` here before drawing any conclusion --
// render-call-pre/post are gated on straddleOpen alone, never on this switch,
// so both appear even when no guest call happened at all (gui3 recorded both,
// pre@4902 post@4918).
#ifndef RR3_FRAME_LOOP_RENDER
#define RR3_FRAME_LOOP_RENDER 1
#endif

// Declared here rather than in rr3/gfx_backend.hpp, for the same reason
// main.cpp declares gfxZeroPageRequest: this is an emulator-only opt-in, not
// part of the graphics contract. The conf file itself stays single-sourced in
// gfx/gfx_backend.cpp. External linkage, so they resolve to the one definition.
const char* gfxRenderThreadName();
bool gfxRenderThreadIsWorker();
void guestViewSetGlContextOwner(uint32_t threadHandle);

namespace {

void noteBootTiming(const char* stage, unsigned long long frame = 0) {
    char detail[160];
    std::snprintf(detail, sizeof(detail), "stage=%s tick=%llu hz=%llu frame=%llu",
                  stage, static_cast<unsigned long long>(armGetSystemTick()),
                  static_cast<unsigned long long>(armGetSystemTickFreq()), frame);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "boot-timing", frame, 0, detail);
}

// Minimal cloudcell vtable stubs. Known call sites:
//   vtable+48   main-render path (void, must preserve this/x0)
//   vtable+136  main-render path (returns bool in x0, 0 = proceed)
//   vtable+272  CloudcellResume (void)
// Fill all slots with safe stubs so no NULL dereference occurs.
//
// EVERY PINNED SLOT GETS ITS OWN TRACING ENTRY. The generic stubs cannot be used
// for pins: slots 6, 8, 17, 18 and 34 were pinned to a shared non-tracing stub,
// so the guest calling slot 18 at 0x13c1fcc was never recorded and the cc-slot
// log silently omitted it. Pinning a scalar slot then made slot 59 "vanish" from
// the trace, which reads exactly like the fix working. A pin that swaps a tracing
// trampoline for a silent one makes the instrument stop reporting the very slot it
// changes -- probe silence is indistinguishable from symptom silence.
void cloudcellTraceSlot(int slot, void* self, uintptr_t caller);

#define RR3_CC_PIN_RECV(n)                                                     \
    extern "C" void* cloudcellPinRecv##n(void* self) {                         \
        cloudcellTraceSlot((n), self,                                          \
                           reinterpret_cast<uintptr_t>(                       \
                               __builtin_return_address(0)));                  \
        return self;                                                           \
    }
#define RR3_CC_PIN_ZERO(n)                                                     \
    extern "C" uint64_t cloudcellPinZero##n(void* self) {                     \
        cloudcellTraceSlot((n), self,                                          \
                           reinterpret_cast<uintptr_t>(                       \
                               __builtin_return_address(0)));                  \
        (void)self;                                                            \
        return 0;                                                              \
    }
#define RR3_CC_PIN_STR(n)                                                      \
    extern "C" uint64_t cloudcellPinStr##n(void* self) {                      \
        cloudcellTraceSlot((n), self,                                          \
                           reinterpret_cast<uintptr_t>(                       \
                               __builtin_return_address(0)));                  \
        (void)self;                                                            \
        return static_cast<uint64_t>(                                         \
            reinterpret_cast<uintptr_t>(kCcEmptyString));                      \
    }

RR3_CC_PIN_RECV(6)   RR3_CC_PIN_ZERO(17) RR3_CC_PIN_RECV(18)
RR3_CC_PIN_RECV(8)   RR3_CC_PIN_RECV(34)
RR3_CC_PIN_ZERO(59)

// Slot 27 (+0xd8) is the "am I authenticated?" decision point.
//
//   FUN_01e0307c:
//     plVar13 = slot43()(*(PTR_...6d5d0));       // factory
//     if ((plVar13->vtable[0xd8]() & 1) == 0) {
//         log("CC: Unable to send Sync, Social Media not initialised.");
//         return;                                 // clean give-up
//     }
//     ... ExclusiveMonitorPass + Yield/nanosleep wait loop ...
//
// The stub returned `self`, i.e. non-zero, so the engine believed it was
// authenticated and entered the wait loop that never ends. Reporting zero
// here is the same truthful answer as slot 46's clock and byte 1217's
// availability flag: this host has no Cloudcell backend, so say so and let the
// engine take its own give-up path.
extern "C" uint64_t cloudcellPinZero27(void* self) {
    cloudcellTraceSlot(27, self,
                       reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    (void)self;
    return 0;
}

// Slot 46 (+0x170) is not a scalar -- it is `double now_ms()`, and the two
// callers read it straight out of the FP return register with no fmov:
//
//   0x13c1fac  blr  x9
//   0x13c1fb0  fcvtzs w8, d0          ; d0, not x0
//   0x13c1fb8  str  w8, [x19,#0x58]   ; last-sync timestamp
//
//   FUN_014c2098: if (last + 600 < (int)now()) FUN_014c1f70();  -- a 600 ms throttle
//
// Returning a uint64 here put the value in x0 while the guest read d0, so the
// throttle compared against whatever happened to be in the FP registers. Pinning
// it to zero was worse: the guard became permanently false and the whole periodic
// sync stopped running. It has to be a real monotonic millisecond clock, which
// is this host truthfully reporting its own time -- not a fabricated service
// response.
extern "C" double cloudcellPinTime46(void* self) {
    cloudcellTraceSlot(46, self,
                       reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    (void)self;
    return static_cast<double>(svcGetSystemTick() / 1000000ULL);
}

// ---------------------------------------------------------------------------
// Per-slot Cloudcell vtable trampolines.
//
// The guest's Cloudcell init (libRealRacing3.so ~0xcd0c34, the function that
// logs "Cloudcell initializing with environment: %s") reaches the synthetic
// object through vtable slots 18 (+0x90) and 44 (+0x160). Before this, every
// unpinned slot shared one i%2 alternation, so we could not see WHICH slot the
// guest calls, how often, or from where. Each slot now has its own entry that
// records (slot, caller, this) under a global budget and then returns exactly
// what the old parity default returned -- observation only, no behaviour change.
//
// Bounded on purpose: a hot slot must not be able to drown the SD card, and the
// budget is a single global atomic (per-thread dedup is not a cap).
// ---------------------------------------------------------------------------
#ifndef RR3_CC_SLOT_TRACE_BUDGET
// 64 was sized before the run got past ordinal 686 and the guest started
// calling slots from its steady-state loop; startup alone burns ~60 of them,
// so every post-boot call was silently dropped. 512 keeps the same "bounded
// so a hot slot cannot flood the SD card" property while leaving the
// steady-state observable -- which is where every remaining question lives.
#define RR3_CC_SLOT_TRACE_BUDGET 512
#endif
constexpr unsigned kCloudcellSlotTraceBudget = RR3_CC_SLOT_TRACE_BUDGET;
std::atomic<unsigned> g_cloudcellSlotTraces{0};

bool consumeCloudcellSlotTraceBudget() {
    unsigned cur = g_cloudcellSlotTraces.load(std::memory_order_relaxed);
    while (cur < kCloudcellSlotTraceBudget) {
        if (g_cloudcellSlotTraces.compare_exchange_weak(
                cur, cur + 1u, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void cloudcellTraceSlot(int slot, void* self, uintptr_t caller) {
    if (!consumeCloudcellSlotTraceBudget()) {
        return;   // exhausted: saturated CAS prevents unsigned wraparound
    }
    // TWO MEASUREMENTS THAT NEED NO ADDRESS ARITHMETIC.
    //
    // (1) The frame record under our own feet. This function has not built a
    // frame of its own, so x29 on entry is still the CALLER's -- the guest's.
    // [x29] and [x29+8] are therefore the guest's own saved frame pointer and
    // return address, read directly out of guest memory. slr is a guest code
    // address that can be trusted without subtracting a load bias, which is the
    // thing the caller field has been getting wrong.
    uintptr_t fp = 0;
    __asm__("mov %0, x29" : "=r"(fp));
    uintptr_t savedFp = 0;
    uintptr_t savedLr = 0;
    if (fp != 0 && (fp & 0xF) == 0) {
        savedFp = *reinterpret_cast<const volatile uintptr_t*>(fp);
        savedLr = *reinterpret_cast<const volatile uintptr_t*>(fp + 8);
    }
    // (2) The eight bytes AT the return address. The first PT_LOAD of
    // libRealRacing3.so is R-X, so this page is readable and these are the
    // actual instruction bytes the guest is about to execute. Comparing them
    // against the same offset in reverse/native/arm64/libRealRacing3.so
    // settles at runtime, with no inference, whether the loaded image is the
    // one on disk.
    uint32_t word0 = 0;
    uint32_t word1 = 0;
    if (caller != 0 && (caller & 3u) == 0u) {
        word0 = *reinterpret_cast<const volatile uint32_t*>(caller);
        word1 = *reinterpret_cast<const volatile uint32_t*>(caller + 4);
    }
    char line[256];
    __builtin_snprintf(line, sizeof(line),
                       "cc-slot: slot=%d self=%llx caller=%llx fp=%llx sfp=%llx "
                       "slr=%llx at=%08x%08x",
                       slot,
                       (unsigned long long)(uintptr_t)self,
                       (unsigned long long)caller,
                       (unsigned long long)fp,
                       (unsigned long long)savedFp,
                       (unsigned long long)savedLr,
                       word0, word1);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", line,
                        300 + static_cast<uint64_t>(slot),
                        static_cast<uint64_t>(slot));
}

// One trampoline per slot, and one table entry per slot, both generated, so
// the two can never drift apart.
// The return value here was originally "even slot -> 0, odd slot -> self".
// That parity rule is wrong: the Cloudcell init (libRealRacing3.so
// 0xcd1014..0xcd35xx) uses several slots as FACTORIES whose return value it
// immediately dereferences as a receiver -- 0xcd1710/0xcd1744 (slot 18) and
// 0xcd1ae4/0xcd1ae8 (slot 8) are both proven, and each time the slot was
// pinned to return `self` the guest walked one step further into init instead
// of faulting on a null read. Unpinned slots therefore default to `self`;
// the few with known-different semantics are overridden by kPins.
#define RR3_CC_SLOT(n)                                                       \
    extern "C" uint64_t cloudcellSlot##n(void* self) {                       \
        cloudcellTraceSlot((n), self,                                        \
                           reinterpret_cast<uintptr_t>(                     \
                               __builtin_return_address(0)));                \
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self));     \
    }
RR3_CC_SLOT(0)  RR3_CC_SLOT(1)  RR3_CC_SLOT(2)  RR3_CC_SLOT(3)
RR3_CC_SLOT(4)  RR3_CC_SLOT(5)  RR3_CC_SLOT(6)  RR3_CC_SLOT(7)
RR3_CC_SLOT(8)  RR3_CC_SLOT(9)  RR3_CC_SLOT(10) RR3_CC_SLOT(11)
RR3_CC_SLOT(12) RR3_CC_SLOT(13) RR3_CC_SLOT(14) RR3_CC_SLOT(15)
RR3_CC_SLOT(16) RR3_CC_SLOT(17) RR3_CC_SLOT(18) RR3_CC_SLOT(19)
RR3_CC_SLOT(20) RR3_CC_SLOT(21) RR3_CC_SLOT(22) RR3_CC_SLOT(23)
RR3_CC_SLOT(24) RR3_CC_SLOT(25) RR3_CC_SLOT(26) RR3_CC_SLOT(27)
RR3_CC_SLOT(28) RR3_CC_SLOT(29) RR3_CC_SLOT(30) RR3_CC_SLOT(31)
RR3_CC_SLOT(32) RR3_CC_SLOT(33) RR3_CC_SLOT(34) RR3_CC_SLOT(35)
RR3_CC_SLOT(36) RR3_CC_SLOT(37) RR3_CC_SLOT(38) RR3_CC_SLOT(39)
RR3_CC_SLOT(40) RR3_CC_SLOT(41) RR3_CC_SLOT(42) RR3_CC_SLOT(43)
RR3_CC_SLOT(44) RR3_CC_SLOT(45) RR3_CC_SLOT(46) RR3_CC_SLOT(47)
RR3_CC_SLOT(48) RR3_CC_SLOT(49) RR3_CC_SLOT(50) RR3_CC_SLOT(51)
RR3_CC_SLOT(52) RR3_CC_SLOT(53) RR3_CC_SLOT(54) RR3_CC_SLOT(55)
RR3_CC_SLOT(56) RR3_CC_SLOT(57) RR3_CC_SLOT(58) RR3_CC_SLOT(59)
RR3_CC_SLOT(60) RR3_CC_SLOT(61) RR3_CC_SLOT(62) RR3_CC_SLOT(63)
#undef RR3_CC_SLOT

#define RR3_CC_TABLE(n) reinterpret_cast<uint64_t>(&cloudcellSlot##n),
constexpr uint64_t kCloudcellSlotTable[64] = {
    RR3_CC_TABLE(0)  RR3_CC_TABLE(1)  RR3_CC_TABLE(2)  RR3_CC_TABLE(3)
    RR3_CC_TABLE(4)  RR3_CC_TABLE(5)  RR3_CC_TABLE(6)  RR3_CC_TABLE(7)
    RR3_CC_TABLE(8)  RR3_CC_TABLE(9)  RR3_CC_TABLE(10) RR3_CC_TABLE(11)
    RR3_CC_TABLE(12) RR3_CC_TABLE(13) RR3_CC_TABLE(14) RR3_CC_TABLE(15)
    RR3_CC_TABLE(16) RR3_CC_TABLE(17) RR3_CC_TABLE(18) RR3_CC_TABLE(19)
    RR3_CC_TABLE(20) RR3_CC_TABLE(21) RR3_CC_TABLE(22) RR3_CC_TABLE(23)
    RR3_CC_TABLE(24) RR3_CC_TABLE(25) RR3_CC_TABLE(26) RR3_CC_TABLE(27)
    RR3_CC_TABLE(28) RR3_CC_TABLE(29) RR3_CC_TABLE(30) RR3_CC_TABLE(31)
    RR3_CC_TABLE(32) RR3_CC_TABLE(33) RR3_CC_TABLE(34) RR3_CC_TABLE(35)
    RR3_CC_TABLE(36) RR3_CC_TABLE(37) RR3_CC_TABLE(38) RR3_CC_TABLE(39)
    RR3_CC_TABLE(40) RR3_CC_TABLE(41) RR3_CC_TABLE(42) RR3_CC_TABLE(43)
    RR3_CC_TABLE(44) RR3_CC_TABLE(45) RR3_CC_TABLE(46) RR3_CC_TABLE(47)
    RR3_CC_TABLE(48) RR3_CC_TABLE(49) RR3_CC_TABLE(50) RR3_CC_TABLE(51)
    RR3_CC_TABLE(52) RR3_CC_TABLE(53) RR3_CC_TABLE(54) RR3_CC_TABLE(55)
    RR3_CC_TABLE(56) RR3_CC_TABLE(57) RR3_CC_TABLE(58) RR3_CC_TABLE(59)
    RR3_CC_TABLE(60) RR3_CC_TABLE(61) RR3_CC_TABLE(62) RR3_CC_TABLE(63)
};
#undef RR3_CC_TABLE

// ---------------------------------------------------------------------------
// Second-level Cloudcell object: the data member at byte offset 0x10.
//
// The first-level cc-slot trace proves the guest reaches our synthetic object
// and that its first-level virtual calls work. What does NOT work is the
// member at +0x10, which s_ccBuf[2] left at zero. libRealRacing3.so
// 0xcd1d80 (inside CC_Helpers::Manager::Manager, 0xcd1014..0xcda8e4):
//
//   cd1d80  ldr  x8, [x28]         ; x28 = *(GOT 0x1f6d5d0) -> our object
//   cd1d84  ldr  x23, [x8, #0x10]  ; x23 = member +0x10  == s_ccBuf[2] == 0
//   cd1d88  ldr  x8, [x23]         ; reads ITS OWN vtable -> ldr from [0]
//
// So s_ccBuf[2] is a pointer to a SEPARATE C++ object, and the guest then
// makes virtual calls on that object. A full capstone sweep of the manager
// body for `mov x0, x23` + `ldr x8,[x8,#imm]` + `blr x8` finds exactly four
// dispatched slots on this second-level object:
//
//   slot  8 (+0x40)  0xcd2e40  -> x22, and 0xcd2e54 does `ldr x8, [x22]`
//                               => FACTORY, return is dereferenced as a
//                                  receiver. Returning `self` is
//                                  self-consistent here (element 0 is the
//                                  vtable), so it keeps the default.
//   slot 11 (+0x58)  0xcd1d90  -> x1, then basic_string ctor at 0xcd1da0
//   slot 15 (+0x78)  0xcd1db0  -> x1, then basic_string ctor at 0xcd1dbc
//   slot 16 (+0x80)  0xcd1e38  -> x1, then basic_string ctor at 0xcd1e48
//
// Slots 11, 15 and 16 are the same shape, so they all get the string
// treatment; 16 is not in the original two-slot brief but was measured, and
// leaving it on the `self` default would just move the fault one instruction
// later. A sweep of 0xcd1d00..0xcd2200 found no path literal being loaded
// there, so the intended CONTENT of those three strings is not derivable from
// the binary yet; they return "" -- NUL-terminated and safe, and the win is
// that the guest no longer dereferences null or runs strlen over an object
// address.
//
// 32 slots, not 16: the highest slot measured is 16, and the caller at
// 0xcd2e60 reads index 5 and 0xcd2e70 index 5 of the receiver's vtable, so
// headroom past the measured range is deliberate rather than incidental.
// ---------------------------------------------------------------------------
constexpr const char* kCcEmptyString = "";

// ---- Cloudcell async-request completion ---------------------------------
//
// Byte 0x4c1 is the guest's "Cloudcell is available" flag, and it gates TWO
// things with opposite polarity: the main-menu loader (0x12aefd8, needs 1) and
// the async-request guard at 0xab2c30 (needs 0, or the request never completes
// and `pending` at 0x1f970c0 sticks at 1 forever). Measured: byte 0 gives
// 46,630 clean frames and no menu; byte 1 wedges the first frame.
//
// So the request has to actually COMPLETE. Guest-side disassembly, closed
// chain (ELF vaddrs):
//   0xab2c30  slot3(obj) -> x1                 ; a GETTER: the endpoint object,
//                                               ; not a callback
//   0xcf1018  ldr x9,[x1] ; ldr x9,[x9,#0x10] ; blr x9
//             x1->vtable[2](x1, str, w2, std::function)
//             the std::function is on the stack: +0 vtable, +8 invoker
//             (0xcf10d4), +0x18 blob  -- 0x28 bytes total
//   later the callee calls it -> 0xcf11d8 (vtable[6]) -> 0xcf10d4
//             ldr x8,[x0] ; ldr x8,[x8,#0x18] ; blr x8
//   -> blob vtable slot 3 = 0xab36f8, whose tail is unconditional:
//        00ab37e4  adrp  x8, #0x1f97000
//        00ab37e8  strb  wzr, [x8, #0xc0]   ; pending = 0
//
// 0xab36f8 has ZERO direct callers (verified with the correct 6-bit B/BL
// opcode mask, 0x05/0x25, over 545,100 branch words) -- it is reachable only
// through that continuation, so invoking the continuation is the only way to
// clear `pending`.
//
// This is NOT faking the service. The real Cloudcell init at 0xbc2dec (0x3ae4
// bytes) contains no pthread_create and no std::thread: responses arrive on a
// JNI callback. Pumping the continuation from the frame loop is the same shape
// as what the real host does. And the offline path is inside the normal
// callback -- 0xab36f8 does `cmp w21,#1 ; cset w21,eq` and writes a success
// bit; a denial is a record with different values, not a separate branch.
// (There IS a `cmp w21,#2` assert in it, which is why the call is gated.)
struct CloudcellContinuation {
    void* vtable;
    void* invoker;
    void* manager;
    void* payload;
    void* blob;
};
constexpr size_t kCcPendingCapacity = 16;
static CloudcellContinuation g_ccPendingQueue[kCcPendingCapacity]{};
static size_t g_ccPendingHead = 0;
static size_t g_ccPendingTail = 0;
static size_t g_ccPendingCount = 0;

// ---- where the continuation gets invoked (ccmode) -------------------------
//
// The delivery site that existed -- the frame loop, two calls below -- is
// unreachable for the run this exists to fix, and unreachable structurally
// rather than by accident:
//
//   The guest calls slot 3 (a getter) and then slot 2 on the endpoint, handing
//   over a std::function. cloudcellEndpointStubRequest below captures it and
//   returns 0 without ever calling it. The only code that ever calls it is
//   cloudcellPumpCompletion(), and its only call site sits AFTER
//   renderTarget(...) in frame 0's body. The guest blocks INSIDE that call, in
//   pure guest code (inbridge=0), after one last fopen. So the host's own call
//   ordering produced a circular wait: the thread that must deliver the answer
//   is the thread waiting for the answer. Two archived reproductions agree --
//   loop-top is logged once (it only logs for frames < 3), the 30-frame
//   heartbeat never arrives, guest-activity is therefore 0, and the
//   continuation has already been captured twice.
//
// "ccmode" moves the delivery point UP to the capture, which is a context that
// is provably running, and picks the thread it runs on:
//
//   now  invoke it inline, right here. Removes the circularity completely; the
//        cost is guest code running RE-ENTRANTLY inside Cloudcell init, which is
//        the invariant cloudcell_defer.h exists to protect.
//   bg   cloudcell_defer() it. cloudcell_pump() drains the whole queue from
//        whichever thread calls it, and the alert-pump thread -- a raw
//        threadCreate thread that exists for exactly this purpose -- calls
//        cloudcell_pump("alert-pump", false) every ~80 ms for the life of the
//        process (jni_bridge.cpp:2508). So the drain needs no new queue, no new
//        thread and no edit to that file; the callback runs on a thread that is
//        still ticking while the game thread is wedged.
//   off  (default, absent key) nothing here, and the frame-loop site is still
//        the only delivery site -- i.e. today's behaviour, unchanged.
//
// The record is shared state in every mode except off, because bg mode writes
// it on the game thread and reads it on the pump thread. libnx Mutex, NOT
// std::mutex, for the reason cloudcell_defer.cpp measured rather than chose:
// a std mutex on a guest-visible path took host CPU from 13.7 s to 80.7 s by
// dragging the guest's pthread shim into a host lock. It is not recursive, so
// the discipline is take -> copy -> drop, and it is NEVER held across the
// invoke below -- that call is a blr into guest ARM64 code and owes this bridge
// nothing, so a lock held across it would be held until the process died.
static Mutex g_ccPendingLock{};

// Take the pending record, or say why there is nothing to take.
//
// Three answers rather than a bool, because the frame-loop caller runs this
// every frame under "ccdone=1" and the caller of an inline "now" delivery can
// run it from inside the guest. "nothing" has to stay SILENT or it would write
// one log line per frame forever, which is the same reason cloudcell_pump takes
// always_log=false on its per-frame site.
//
// The record is left in place when it is unusable, exactly as it was before
// this lock existed: an unusable vtable is a finding to keep re-reporting, not
// something to consume.
enum class CcTake { kNothing, kUnusable, kTaken };
static CcTake takePendingContinuation(CloudcellContinuation* out,
                                      void** slot6Out) {
    CcTake result = CcTake::kNothing;
    mutexLock(&g_ccPendingLock);
    while (g_ccPendingCount > 0) {
        const CloudcellContinuation& front = g_ccPendingQueue[g_ccPendingHead];
        if (front.vtable == nullptr) {
            g_ccPendingQueue[g_ccPendingHead] = {};
            g_ccPendingHead = (g_ccPendingHead + 1) % kCcPendingCapacity;
            --g_ccPendingCount;
            continue;
        }
        auto** vtable = reinterpret_cast<void**>(front.vtable);
        if (vtable != nullptr && vtable[6] != nullptr) {
            *out = front;
            *slot6Out = vtable[6];
            result = CcTake::kTaken;
        } else {
            *out = front;
            result = CcTake::kUnusable;
        }
        g_ccPendingQueue[g_ccPendingHead] = {};
        g_ccPendingHead = (g_ccPendingHead + 1) % kCcPendingCapacity;
        --g_ccPendingCount;
        break;
    }
    mutexUnlock(&g_ccPendingLock);
    return result;
}

void cloudcellPumpCompletion(const char* mode);

// x1->vtable[2](x1, str, w2, w3, &record)  -- the guest's call at 0xcf107c.
//
// ABI, recovered from the binary and verified byte-for-byte with capstone
// against a control (0x12aefd8 reads back `ldrb w8,[x0,#0x4c1]` from bytes
// 08045339):
//
//   0xcf1050  ldp  w8, w3, [x0, #8]   ; w2 = [obj+8], w3 = [obj+0xc], BOTH 32-bit
//   0xcf105c  str  x21, [sp, #0x20]   ; x21 = sp, saved across the call
//   0xcf1068  mov  x4, sp             ; <-- THE CONTINUATION IS IN x4
//   0xcf106c  mov  x0, x1             ; self
//   0xcf1070  ldr  x9, [x9, #0x10]    ; slot 2
//   0xcf1074  mov  x1, x2             ; const char* into a caller's std::string
//   0xcf1078  mov  w2, w8
//   0xcf107c  blr  x9
//
// So this stub used to read the WRONG REGISTER. It took x3 as the
// continuation pointer, but x3 is a 32-bit scalar field loaded by `ldp w8,
// w3` -- encoding bits[31:30]=00, which cannot carry a 64-bit pointer at ANY
// of the 25 call sites of 0xcf1018. That is why every archived run logged
//
//   vtable=0x0 invoker=0x0 manager=0x0 payload=0x0 blob=0x0 w2=10795
//
// and why one of the two calls logged "fn was NULL": x3 was the small
// constant 0x1da0 (7584) at the confirmed site and 0 at another.
//
// Corroboration that the numbers are the right ones and not coincidence:
// call site 0xab2d1c builds its object with `stur q0,[x0,#8]` from
// .rodata:0x388280 = 2b2a0000 a01d0000 ..., so w2 = 0x2a2b = 10795 -- the
// logged w2 exactly -- and w3 = 0x1da0.
//
// The continuation record is the callee's incoming stack frame: x4 = sp, and
// the five 64-bit words are vptr, invoker, manager, payload, &record, which is
// what CloudcellContinuation above already declares.
//
// Delivery stays on vtable slot 6. After the call returns the guest does
//   0xcf1084 ldr x0,[sp,#0x20] ; 0xcf1088 cmp x21,x0 ; 0xcf108c b.eq #0xcf10a0
// which is a frame-integrity DISPATCH, not a self-comparison: [sp+0x20] held
// sp before the call, so equality means the callee left it alone and the
// guest takes vptr[4] (0xcf11d0 = a bare `ret`, because the response has not
// arrived yet), while inequality means it was clobbered and the guest takes
// vptr[5] (0xcf11d4 = operator delete). Neither delivers anything. vptr[6] is
// 0xcf11d8, a real prologue, and it is the only entry with code -- which is
// why the host stores the record and calls it later.
extern "C" uint64_t cloudcellEndpointStubRequest(void* self, const void* str,
                                                 uint32_t w2, uint32_t w3,
                                                 const CloudcellContinuation* cont) {
    (void)self;
    (void)str;
    (void)w3;
    if (cont != nullptr && cont->vtable != nullptr) {
        // Copied under the lock, not read out of the global for the log below:
        // with "bg" set, a drain thread can take and clear this record between
        // the store above and the snprintf, and an unlocked read of it here
        // would print the zeros the other thread just left behind -- i.e. a log
        // line that contradicts itself.
        CloudcellContinuation captured{};
        size_t queuedDepth = 0;
        {
            mutexLock(&g_ccPendingLock);
            if (g_ccPendingCount == kCcPendingCapacity) {
                // Ring full: drop oldest slot so newest request is preserved.
                g_ccPendingHead = (g_ccPendingHead + 1) % kCcPendingCapacity;
                --g_ccPendingCount;
            }
            g_ccPendingQueue[g_ccPendingTail] = *cont;
            g_ccPendingTail = (g_ccPendingTail + 1) % kCcPendingCapacity;
            ++g_ccPendingCount;
            queuedDepth = g_ccPendingCount;
            captured = *cont;
            mutexUnlock(&g_ccPendingLock);
        }
        char diag[256];
        __builtin_snprintf(diag, sizeof(diag),
            "cc-endpoint-request: captured vtable=%p invoker=%p manager=%p"
            " payload=%p blob=%p w2=%u w3=%u q=%zu",
            captured.vtable, captured.invoker, captured.manager,
            captured.payload, captured.blob, w2, w3, queuedDepth);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "cc-endpoint-request", 249, 0, diag);

        // Deliver from HERE, the only context on the capture path that is not
        // downstream of the call the guest is wedged in.
        const char* mode = gfxCloudcellCompleteMode();
        if (std::strcmp(mode, "now") == 0) {
            // Inline. Re-entrant by construction -- the guest is still inside
            // the Cloudcell call that produced this request -- which is the
            // hazard cloudcell_defer.h exists to prevent, so this mode is a
            // bounded A/B and not the safe one.
            cloudcellPumpCompletion("now");
        }
        else if (std::strcmp(mode, "bg") == 0) {
            // Deferred. Nothing is passed in: the record lives in
            // g_ccPending, which the drain reads under g_ccPendingLock.
            cloudcell_defer("cc.continuation", []() { cloudcellPumpCompletion("bg"); });
        }
    } else {
        char diag[160];
        __builtin_snprintf(diag, sizeof(diag),
            "cc-endpoint-request: no continuation, cont=%p vtable=%p w2=%u w3=%u",
            (const void*)cont,
            (const void*)(cont != nullptr ? cont->vtable : nullptr), w2, w3);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "cc-endpoint-request", 249, 0, diag);
    }
    return 0;
}

// slot 3 must return an OBJECT, not a scalar: the caller does `ldr x9,[x1]`
// and treats the result as a vtable. Returning `self` (the default stub
// behaviour) makes it dereference the Cloudcell object's own first word.
//
// EVERY entry of that vtable must be populated, or the guest branches to zero.
// This object used to have exactly one --
//
//   009f2a60  ldr  x0, [x21]        ; Cloudcell object
//   009f2a64  ldr  x8, [x0]
//   009f2a68  ldr  x8, [x8, #0x18]  ; slot 3 -> here
//   009f2a6c  blr  x8               ; returns the endpoint
//   009f2a70  ldr  x8, [x0]
//   009f2a74  ldr  x8, [x8, #0x20]  ; endpoint vtable index 4  == 0
//   009f2a78  blr  x8               ; *** branch to 0
//   009f2a7c  add  x0, sp, #8       ; never reached
//
// and that single instruction was the whole "hang": the thread jumped to
// address 0, which is inside the guest space, so it made no imports, held no
// host lock, and consumed no CPU -- exactly the signature the run showed
// (inbridge=0, delta=0, idle_ms=280239). The census agrees independently:
// the wedged thread's x30 is 0x2105e3fa7c in 66 of 66 guest-classified
// samples, which is mainBias+0x9f2a7c -- the return address of that blr.
//
// Every index below 8 gets a real function that logs which index was asked
// for. That is deliberately not an implementation: we do not yet know what
// the guest wants from indices other than 2, and a legible fault that names
// itself is worth more than a plausible-looking value that corrupts state
// quietly. Returning 0 here turns "hangs forever with no output" into either
// progress or a crash report that points straight at the next index.
#define RR3_CC_ENDPOINT_SLOT(n)                                              \
    extern "C" uint64_t cloudcellEndpointSlot##n(void* self) {               \
        char diag[128];                                                      \
        __builtin_snprintf(diag, sizeof(diag),                               \
                            "cc-endpoint-slot: index=%d self=%p", (n), self);\
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",  \
                            "cc-endpoint-slot", 249, 0, diag);               \
        return 0;                                                            \
    }

RR3_CC_ENDPOINT_SLOT(0)
RR3_CC_ENDPOINT_SLOT(1)
RR3_CC_ENDPOINT_SLOT(3)
RR3_CC_ENDPOINT_SLOT(4)
RR3_CC_ENDPOINT_SLOT(5)
RR3_CC_ENDPOINT_SLOT(6)
RR3_CC_ENDPOINT_SLOT(7)
#undef RR3_CC_ENDPOINT_SLOT

// Every UNPINNED first-level Cloudcell slot needs a real function too, for the
// same reason the endpoint vtable needed one. s_ccVtable is 64 entries and only
// ten of them ever had a target -- eight semantic pins plus slot 3 -- so any
// guest call to one of the other 54 was `blr` to address 0.
//
// That is not hypothetical: ccdeliver4 wedged on exactly
//   0xb44808  ldr x8,[x19] ; 0xb44814 ldr x8,[x8,#0x60] ; 0xb44818 blr x8
// i.e. first-level index 12. The second-level table (s_cc2Vtable) is filled
// from kCloudcell2SlotTable and does not have this problem, which is why the
// cc-slot histogram showed slot 12 "being called" four times -- those were the
// second-level calls, and the first-level one is the one that jumped to zero.
//
// As with the endpoint slots this logs, but it MUST return `self` and not 0.
// An unpinned first-level slot is often a GETTER, and the caller dereferences
// the RETURN VALUE as an object rather than calling it. That is exactly this:
//
//   0xb3bc30  ldr  x8, [x8, #0x28]  ; slot 5
//   0xb3bc34  ldr  x9, [x8]         ; the RESULT, used as a vtable
//   0xb3bc3c  ldr  x9, [x9, #0x80]
//   0xb3bc40  blr  x9               ; <- wedged here, lr=0xb3bc44
//
// Returning 0 there makes the guest dereference address 0, read 0x80 bytes
// past it and branch to whatever is found -- which is how the fill below
// turned a working "returns self" into a new wedge in ccdeliver5. `self` is
// the right answer because s_ccBuf[0] is s_ccVtable, so [self] is already a
// valid vtable and index 16 of it is now a real function.
#define RR3_CC_UNPINNED(n)                                                   \
    extern "C" uint64_t cloudcellUnpinned##n(void* self) {                   \
        char d[128];                                                         \
        __builtin_snprintf(d, sizeof(d),                                     \
                           "cc-slot-unpinned: slot=%d self=%p", (n), self);  \
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",  \
                            "cc-slot-unpinned", 249, 0, d);                   \
        return reinterpret_cast<uint64_t>(self);                            \
    }
RR3_CC_UNPINNED(0) RR3_CC_UNPINNED(1) RR3_CC_UNPINNED(2) RR3_CC_UNPINNED(3)
RR3_CC_UNPINNED(4) RR3_CC_UNPINNED(5) RR3_CC_UNPINNED(6) RR3_CC_UNPINNED(7)
RR3_CC_UNPINNED(8) RR3_CC_UNPINNED(9) RR3_CC_UNPINNED(10) RR3_CC_UNPINNED(11)
RR3_CC_UNPINNED(12) RR3_CC_UNPINNED(13) RR3_CC_UNPINNED(14) RR3_CC_UNPINNED(15)
RR3_CC_UNPINNED(16) RR3_CC_UNPINNED(17) RR3_CC_UNPINNED(18) RR3_CC_UNPINNED(19)
RR3_CC_UNPINNED(20) RR3_CC_UNPINNED(21) RR3_CC_UNPINNED(22) RR3_CC_UNPINNED(23)
RR3_CC_UNPINNED(24) RR3_CC_UNPINNED(25) RR3_CC_UNPINNED(26) RR3_CC_UNPINNED(27)
RR3_CC_UNPINNED(28) RR3_CC_UNPINNED(29) RR3_CC_UNPINNED(30) RR3_CC_UNPINNED(31)
RR3_CC_UNPINNED(32) RR3_CC_UNPINNED(33) RR3_CC_UNPINNED(34) RR3_CC_UNPINNED(35)
RR3_CC_UNPINNED(36) RR3_CC_UNPINNED(37) RR3_CC_UNPINNED(38) RR3_CC_UNPINNED(39)
RR3_CC_UNPINNED(40) RR3_CC_UNPINNED(41) RR3_CC_UNPINNED(42) RR3_CC_UNPINNED(43)
RR3_CC_UNPINNED(44) RR3_CC_UNPINNED(45) RR3_CC_UNPINNED(46) RR3_CC_UNPINNED(47)
RR3_CC_UNPINNED(48) RR3_CC_UNPINNED(49) RR3_CC_UNPINNED(50) RR3_CC_UNPINNED(51)
RR3_CC_UNPINNED(52) RR3_CC_UNPINNED(53) RR3_CC_UNPINNED(54) RR3_CC_UNPINNED(55)
RR3_CC_UNPINNED(56) RR3_CC_UNPINNED(57) RR3_CC_UNPINNED(58) RR3_CC_UNPINNED(59)
RR3_CC_UNPINNED(60) RR3_CC_UNPINNED(61) RR3_CC_UNPINNED(62) RR3_CC_UNPINNED(63)
#undef RR3_CC_UNPINNED

extern "C" void* cloudcellSlot3Endpoint(void* self) {
    (void)self;
    static uint64_t s_endpointVtable[8] = {};
    static uint64_t s_endpointObject[4] = {};
    if (s_endpointVtable[2] == 0) {
        s_endpointVtable[0] = reinterpret_cast<uint64_t>(&cloudcellEndpointSlot0);
        s_endpointVtable[1] = reinterpret_cast<uint64_t>(&cloudcellEndpointSlot1);
        // 2 is the request capture, installed by cloudcellEndpointStubRequest
        // below's own registration; keep it last so the check above still
        // distinguishes "first call" from "already built".
        s_endpointVtable[2] = reinterpret_cast<uint64_t>(&cloudcellEndpointStubRequest);
        s_endpointVtable[3] = reinterpret_cast<uint64_t>(&cloudcellEndpointSlot3);
        s_endpointVtable[4] = reinterpret_cast<uint64_t>(&cloudcellEndpointSlot4);
        s_endpointVtable[5] = reinterpret_cast<uint64_t>(&cloudcellEndpointSlot5);
        s_endpointVtable[6] = reinterpret_cast<uint64_t>(&cloudcellEndpointSlot6);
        s_endpointVtable[7] = reinterpret_cast<uint64_t>(&cloudcellEndpointSlot7);
    }
    s_endpointObject[0] = reinterpret_cast<uint64_t>(s_endpointVtable);
    return s_endpointObject;
}

// Call the saved continuation once. 0x14-byte record, matching the guest's own
// reads (0xab36f8 decodes three ints from it). Left all-zero deliberately: the
// offline branch is a record with non-success values, not a special path.
//
// This is a FAILURE record and stays one. There is no Cloudcell server behind
// this stub, so no authentication is invented, no response body is invented and
// no success bit is invented: the guest gets a denial it can decode, clears
// `pending`, and takes its own offline branch. That is the honest outcome, and
// the alternative -- forging a success -- is the one thing this port must not do.
//
// `mode` is the delivery path that got here ("now", "bg" or "frame") and is
// logged, because "the continuation never ran" and "it ran on the wrong thread"
// are different failures and only the thread field separates them.
void cloudcellPumpCompletion(const char* mode) {
    // Drain ALL queued continuations FIFO so concurrent Cloudcell endpoint
    // requests never overwrite each other and stall behind an infinite spinner.
    for (int drained = 0; drained < 64; ++drained) {
        CloudcellContinuation saved{};
        void* slot6 = nullptr;
        const CcTake take = takePendingContinuation(&saved, &slot6);
        if (take == CcTake::kNothing) {
            return;
        }
        if (take == CcTake::kUnusable) {
            static bool g_unusableReported = false;
            if (!g_unusableReported) {
                g_unusableReported = true;
                char diag[160];
                __builtin_snprintf(diag, sizeof(diag),
                    "cc-complete: SKIPPED, mode=%s thread=0x%x pending_vtable=%p"
                    " slot6=%p (one-shot)", mode != nullptr ? mode : "(null)",
                    (unsigned)threadGetCurHandle(), saved.vtable, nullptr);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "cc-complete", 249, 0, diag);
            }
            continue;
        }
        char diag[192];
        __builtin_snprintf(diag, sizeof(diag),
            "cc-deliver: mode=%s thread=0x%x valid=1 pending_vtable=%p slot6=%p"
            " record=0x14-zero", mode != nullptr ? mode : "(null)",
            (unsigned)threadGetCurHandle(), saved.vtable, slot6);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "cc-deliver", 268, 0, diag);
        using PFNInvoke = void (*)(void*, void*);
        auto invoke = reinterpret_cast<PFNInvoke>(slot6);
        uint8_t record[0x14] = {};
        invoke(&saved, record);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "cc-complete-returned", 249, 0);
    }
}


extern "C" uint64_t cloudcellVtableStubString(void* self) {
    (void)self;
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(kCcEmptyString));
}

void cloudcellTraceSlot2(int slot, void* self, uintptr_t caller) {
    // Same global budget as first level, on purpose: one cap for the whole
    // Cloudcell wedge, so no level can starve the other and a hot slot still
    // cannot flood the SD card.
    if (!consumeCloudcellSlotTraceBudget()) {
        return;   // exhausted: saturated CAS prevents unsigned wraparound
    }
    char line[128];
    __builtin_snprintf(line, sizeof(line),
                       "cc2-slot: slot=%d self=%llx caller=%llx", slot,
                       (unsigned long long)(uintptr_t)self,
                       (unsigned long long)caller);
    // Ordinals 400+ so the two levels stay separable in the log as well as by
    // the cc2-slot prefix.
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", line,
                        400 + static_cast<uint64_t>(slot),
                        static_cast<uint64_t>(slot));
}

#define RR3_CC2_SLOT(n)                                                      \
    extern "C" uint64_t cloudcellSlot2_##n(void* self) {                     \
        cloudcellTraceSlot2((n), self,                                       \
                            reinterpret_cast<uintptr_t>(                     \
                                __builtin_return_address(0)));                \
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self));     \
    }
RR3_CC2_SLOT(0)  RR3_CC2_SLOT(1)  RR3_CC2_SLOT(2)  RR3_CC2_SLOT(3)
RR3_CC2_SLOT(4)  RR3_CC2_SLOT(5)  RR3_CC2_SLOT(6)  RR3_CC2_SLOT(7)
RR3_CC2_SLOT(8)  RR3_CC2_SLOT(9)  RR3_CC2_SLOT(10) RR3_CC2_SLOT(11)
RR3_CC2_SLOT(12) RR3_CC2_SLOT(13) RR3_CC2_SLOT(14) RR3_CC2_SLOT(15)
RR3_CC2_SLOT(16) RR3_CC2_SLOT(17) RR3_CC2_SLOT(18) RR3_CC2_SLOT(19)
RR3_CC2_SLOT(20) RR3_CC2_SLOT(21) RR3_CC2_SLOT(22) RR3_CC2_SLOT(23)
RR3_CC2_SLOT(24) RR3_CC2_SLOT(25) RR3_CC2_SLOT(26) RR3_CC2_SLOT(27)
RR3_CC2_SLOT(28) RR3_CC2_SLOT(29) RR3_CC2_SLOT(30) RR3_CC2_SLOT(31)
#undef RR3_CC2_SLOT

#define RR3_CC2_TABLE(n) reinterpret_cast<uint64_t>(&cloudcellSlot2_##n),
constexpr uint64_t kCloudcell2SlotTable[32] = {
    RR3_CC2_TABLE(0)  RR3_CC2_TABLE(1)  RR3_CC2_TABLE(2)  RR3_CC2_TABLE(3)
    RR3_CC2_TABLE(4)  RR3_CC2_TABLE(5)  RR3_CC2_TABLE(6)  RR3_CC2_TABLE(7)
    RR3_CC2_TABLE(8)  RR3_CC2_TABLE(9)  RR3_CC2_TABLE(10) RR3_CC2_TABLE(11)
    RR3_CC2_TABLE(12) RR3_CC2_TABLE(13) RR3_CC2_TABLE(14) RR3_CC2_TABLE(15)
    RR3_CC2_TABLE(16) RR3_CC2_TABLE(17) RR3_CC2_TABLE(18) RR3_CC2_TABLE(19)
    RR3_CC2_TABLE(20) RR3_CC2_TABLE(21) RR3_CC2_TABLE(22) RR3_CC2_TABLE(23)
    RR3_CC2_TABLE(24) RR3_CC2_TABLE(25) RR3_CC2_TABLE(26) RR3_CC2_TABLE(27)
    RR3_CC2_TABLE(28) RR3_CC2_TABLE(29) RR3_CC2_TABLE(30) RR3_CC2_TABLE(31)
};
#undef RR3_CC2_TABLE

// Global renderTarget address for menu loader stub.
static uintptr_t g_renderTarget = 0;

// ---------------------------------------------------------------------------
// EGL autopsy.
//
// "the log stops at view-egl-get-display" is a stop-sign, not a diagnosis.
// The breadcrumb now brackets the call on both sides (probe-begin,
// get-display-ret, init-begin) so the hang is pinned to a single EGL entry
// point instead of a whole function.
//
// A note on a rejected instrument: an in-guest watchdog THREAD was tried here
// to separate "spinning" from "deadlocked" in-process. It cannot work on Eden
// -- a thread created through the guest pthread bridge never gets scheduled
// out of svcSleepThread there, so it silently produces no heartbeats and looks
// exactly like the hang it was built to detect. The spin/freeze discriminator
// lives on the HOST instead: Test-OnEden.ps1 samples eden.exe CPU every 10 s
// and archives the series, where a spin climbs steadily and a deadlock
// collapses to ~0.
//
// eglQueryString(EGL_NO_DISPLAY, ...) is legal per spec and touches no device,
// so it separates "Mesa's own init hangs" from "opening a display hangs".
// ---------------------------------------------------------------------------
static const char* kEglWatchdogPath = "sdmc:/switch/rr3-native-rehost.egl-probe.log";

// THE EGL WATCHDOG'S OWN LOG LINE.  It is a diagnostic that the probe uses
// while it is armed, so it is kept even when the arming path is compiled out.
[[maybe_unused]] void appendWatchdogLine(const char* text) {
    if (!gfxPerCallLog()) {
        return;
    }
    std::FILE* f = std::fopen(kEglWatchdogPath, "ab");
    if (f == nullptr) {
        return;
    }
    std::fprintf(f, "%s\n", text);
    std::fflush(f);
    std::fclose(f);
}

// Menu-loader vtable stub. Called at 0x12af010 as:
//   obj->vtable[21](obj, 2, 0x60)
// Calls FUN_01175720 (XML loader) to load menu layout.
// FUN_01175720: ELF 0x1175720, delta from onViewRenderJNI = -0x13DEF4.
extern "C" uint64_t menuLoaderStub(void* self, int mode, int res) {
    (void)mode;
    (void)res;
    // Reached only if the host's stub owns slot 21. With menugate=1 the guest
    // normally keeps its OWN vtable (see menu-loader-slot21), so this firing or
    // not is itself the measurement that separates the two implementations.
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "menu-loader-stub-enter", 249, 0,
                        "menuLoaderStub entered: obj->vtable[21](obj,2,0x60)");
    // Allocate 592-byte object for XML loader.
    static uint64_t s_menuObj[74] = {};  // 592 bytes
    // FUN_01175720(object, filename, flags)
    using XmlLoaderFn = void* (*)(void*, const char*, int);
    // Delta from onViewRenderJNI (ELF 0x12B3614) to FUN_01175720 (ELF 0x1175720).
    constexpr uint64_t kXmlLoaderDelta = 0x0013DEF4ULL;
    const uintptr_t xmlLoader = g_renderTarget - kXmlLoaderDelta;
    const char* menuFile = "ESportsMainMenu.xml";
    reinterpret_cast<XmlLoaderFn>(xmlLoader)(s_menuObj, menuFile, 0);
    return reinterpret_cast<uint64_t>(self);
}

constexpr const char* kCreatedExport =
    "Java_com_firemint_realracing_MainActivity_onViewCreatedJNI";
constexpr const char* kChangedExport =
    "Java_com_firemint_realracing_MainActivity_onViewChangedJNI";
// Defined in multi_dso_linker.cpp. Walks the global segment table and reports each
// mapping's owner/slave pair -- the writable alias of guest .text.
extern "C" void reportSegmentOwnerSlave();
extern "C" void rr3RootPcSamplerStart(void);
extern "C" void* guestCodeWritableAddress(uintptr_t guestAddress);
// Defined in jni_compat/classes/cc_http_request.cpp. Takes a LATE sample of
// the guest's Cloudcell ServerTimeManager, so a run can tell "the guest's
// server-time handler never ran" from "it ran after the response
// exchange". The frame counter is passed so every line is anchored to
// the guest's own progress. Returns true when a sample was taken.
extern "C" bool rr3ServerTimeManagerProbe(const char* phase,
                                          unsigned long long frames);
// Defined in jni_compat/classes/cc_http_request.cpp. ONE compact
// cc::HttpRequestManager census line per 240-frame tick, anchored to the
// guest's frame counter, so the whole run is observed instead of the
// first four samples.
extern "C" void rr3HttpManagerFrameTick(unsigned long long frames);

constexpr const char* kRenderExport =
    "Java_com_firemint_realracing_MainActivity_onViewRenderJNI";
constexpr const char* kFocusExport =
    "Java_com_firemint_realracing_MainActivity_onWindowFocusChangedJNI";

void recordEglFailure(GuestViewProbe& probe) {
    probe.eglError = static_cast<uint32_t>(eglGetError());
}

// A probe that stops logging and returns a failure code is indistinguishable
// from a hang in the breadcrumb log -- that is how "Eden hangs at
// eglGetDisplay" survived as a belief when Mesa was in fact returning
// EGL_NO_DISPLAY in under a millisecond. Every terminal path logs.
void logEglFailure(const char* stage, EGLDisplay display, GuestViewProbe& probe) {
    recordEglFailure(probe);
    char diag[128];
    __builtin_snprintf(diag, sizeof(diag),
        "egl-fail: stage=%s display=%p eglError=0x%x", stage,
        reinterpret_cast<void*>(display), (unsigned)probe.eglError);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        diag, 249, 3);
}

void releaseEgl(EGLDisplay display, EGLSurface surface, EGLContext context) {
    if (display != EGL_NO_DISPLAY) {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        guestViewSetGlContextOwner(0u);
        if (context != EGL_NO_CONTEXT) {
            eglDestroyContext(display, context);
        }
        if (surface != EGL_NO_SURFACE) {
            eglDestroySurface(display, surface);
        }
        eglTerminate(display);
    }
}

// ---------------------------------------------------------------------------
// The offscreen target: a surface of the VIEW size.
//
// The guest lays out for the view size and sets its viewport to it, so the
// target has to be that big -- the 1280x720 window cannot hold it.  The port
// therefore owns an FBO of the view size (a colour texture AND a depth
// renderbuffer, because the 3D scene needs depth), binds it before the
// guest's frame -- the guest never binds a framebuffer itself, so nothing can
// unbind it -- and scales it into the window after the frame with a texture
// and a full-screen quad.
//
// glBlitFramebuffer is NOT available: the context is GLES2 and the port
// compiles against <GLES2/gl2.h>, which has no such entry point.  So the blit
// is the port's own, and it is the pattern graphics_probe.cpp already uses
// (a texture, a program, a client-side quad, glDrawArrays).
//
// EVERY STEP IS GATED.  If the target or the program cannot be made, the port
// says so and the view stays 1280x720: the game then runs exactly as before,
// and never as a corner crop.
struct HdTarget {
    GLuint fbo = 0;
    GLuint color = 0;
    GLuint depth = 0;
    GLuint program = 0;
    GLuint vbo = 0;
    GLint aPos = -1;
    GLint aUV = -1;
    GLint uTex = -1;
    int width = 0;
    int height = 0;
    bool ready = false;
};

HdTarget g_hdTarget;

// WHERE THE PICTURE IS.
//
// Two questions were still open after q75 (archive
// 20261101-051136-eden-rr3-q75-hdviewport): the window came out EMPTY --
// not "flat", not "in a corner": one distinct colour, rgba(0,0,0,0), 0%
// coverage -- while the guest was provably alive (33 160 scissor calls, text
// quads with real ink in them).
//
// The window alone cannot separate the two possible causes:
//   (a) the guest never drew into the port's target, so there is nothing to
//       scale, and
//   (b) the guest drew into the target and the port's blit failed to copy it
//       out.
//
// So the port RECORDS what the guest's frame left behind -- which framebuffer
// was bound, what the viewport was, what glGetError() said after the blit --
// and READS BACK three places at the same frame: the window, the port's
// target, and whatever framebuffer the guest left bound.  One frame, three
// pictures, named.
//
// Read-only.  glGetIntegerv and glReadPixels change nothing the guest can
// observe; the only state touched is the port's own framebuffer binding, and
// it is restored.
static GLint g_hdBoundAfterRender = -1;
static GLint g_hdViewportAfterRender[4] = { -1, -1, -1, -1 };
static GLint g_hdErrorAfterBlit = -1;
static GLint g_hdErrorBeforeBlit = -1;
static uint32_t g_hdLastDrawsIntoTarget = 0;
static uint32_t g_hdLastBindChanges = 0;

// Five points of a framebuffer, enough to tell "empty" from "has a picture"
// without paying for a full readback: the four corners and the centre.
static void hdSampleFive(GLuint fbo, int w, int h, unsigned* out) {
    static const float kFx[5] = { 0.02f, 0.98f, 0.50f, 0.50f, 0.50f };
    static const float kFy[5] = { 0.02f, 0.02f, 0.02f, 0.98f, 0.50f };
    // The port's own binds: the tracer must not redirect them.
    guestViewSetHostBinding(true);
    if (fbo != 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    }
    for (int i = 0; i < 5; ++i) {
        const int x = static_cast<int>(kFx[i] * static_cast<float>(w - 1));
        const int y = static_cast<int>(kFy[i] * static_cast<float>(h - 1));
        unsigned char px[4] = { 0, 0, 0, 0 };
        glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        out[i] = (static_cast<unsigned>(px[0]) << 24) |
                 (static_cast<unsigned>(px[1]) << 16) |
                 (static_cast<unsigned>(px[2]) << 8) |
                  static_cast<unsigned>(px[3]);
    }
    guestViewSetHostBinding(false);
}

const char* kHdVertexSource =
    "attribute vec2 aPos;\n"
    "attribute vec2 aUV;\n"
    "varying vec2 vUV;\n"
    "void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }\n";

const char* kHdFragmentSource =
    "precision mediump float;\n"
    "varying vec2 vUV;\n"
    "uniform sampler2D uTex;\n"
    "void main() { gl_FragColor = texture2D(uTex, vUV); }\n";

bool hdCompileProgram() {
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    if (vs == 0) {
        return false;
    }
    glShaderSource(vs, 1, &kHdVertexSource, nullptr);
    glCompileShader(vs);
    GLint ok = GL_FALSE;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        return false;
    }
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    if (fs == 0) {
        return false;
    }
    glShaderSource(fs, 1, &kHdFragmentSource, nullptr);
    glCompileShader(fs);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        return false;
    }
    const GLuint program = glCreateProgram();
    if (program == 0) {
        return false;
    }
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "aPos");
    glBindAttribLocation(program, 1, "aUV");
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
        return false;
    }
    g_hdTarget.program = program;
    g_hdTarget.aPos = glGetAttribLocation(program, "aPos");
    g_hdTarget.aUV = glGetAttribLocation(program, "aUV");
    g_hdTarget.uTex = glGetUniformLocation(program, "uTex");
    return g_hdTarget.aPos >= 0 && g_hdTarget.aUV >= 0 && g_hdTarget.uTex >= 0;
}

bool hdTargetCreate(int width, int height) {
    if (width <= 0 || height <= 0) {
        return false;
    }
    if (g_hdTarget.ready) {
        return true;
    }
    if (!hdCompileProgram()) {
        char diag[128];
        __builtin_snprintf(diag, sizeof(diag),
                           "the blit program did not build; the view stays "
                           "1280x720");
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "hd-target", 258, 0, diag);
        return false;
    }
    glGenTextures(1, &g_hdTarget.color);
    glBindTexture(GL_TEXTURE_2D, g_hdTarget.color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &g_hdTarget.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_hdTarget.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           g_hdTarget.color, 0);
    glGenRenderbuffers(1, &g_hdTarget.depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_hdTarget.depth);
    // Attach packed depth+stencil (GL_DEPTH24_STENCIL8_OES) when supported so
    // native in-race HUD and minimap stencil passes (stExtHudTest / stMinimapTest)
    // render accurately inside offscreen HD targets as well as the main surface.
    constexpr GLenum kDepth24Stencil8Oes = 0x88F0u;
    glRenderbufferStorage(GL_RENDERBUFFER, kDepth24Stencil8Oes, width, height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
                             g_hdTarget.depth);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                             g_hdTarget.depth);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                                 GL_RENDERBUFFER, 0);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, width, height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                 GL_RENDERBUFFER, g_hdTarget.depth);
        status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        char diag[128];
        __builtin_snprintf(diag, sizeof(diag),
                           "offscreen target %dx%d is INCOMPLETE (status=0x%x); "
                           "the view stays 1280x720",
                           width, height, static_cast<unsigned>(status));
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "hd-target", 258, 0, diag);
        return false;
    }
    g_hdTarget.width = width;
    g_hdTarget.height = height;
    g_hdTarget.ready = true;
    // Now the view may exceed the surface: there IS a surface of the view
    // size.  gfxViewWidth() stops clamping because of this.
    gfxSetOffscreenTargetReady(true);
    char diag[160];
    __builtin_snprintf(diag, sizeof(diag),
                       "offscreen target %dx%d created: the guest renders into "
                       "it and the port scales it into the window",
                       width, height);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "hd-target", 258, 0, diag);
    return true;
}

// The guest's frame goes into the target, if there is one.
void hdTargetBind() {
    if (!g_hdTarget.ready) {
        return;
    }
    // The port's own bind: the tracer must not redirect it (it is already
    // the target).
    guestViewSetHostBinding(true);
    glBindFramebuffer(GL_FRAMEBUFFER, g_hdTarget.fbo);
    guestViewSetHostBinding(false);
}

// And the target goes into the window, scaled.
void hdTargetBlit(int outWidth, int outHeight) {
    if (!g_hdTarget.ready || outWidth <= 0 || outHeight <= 0) {
        return;
    }
    // THE VIEWPORT IS CONTEXT STATE, NOT FRAMEBUFFER STATE.
    //
    // The blit sets the viewport to the window size to draw the quad, and
    // the guest's viewport is whatever the guest last set.  If the guest
    // sets its viewport once (at start-up) and the blit then overwrites it,
    // the guest's NEXT frame composites into the target through a 1280x720
    // viewport -- and the picture lands in a corner of a 2048x1152 target.
    // So the viewport is put back exactly as it was.
    GLint savedViewport[4] = { 0, 0, 0, 0 };
    glGetIntegerv(GL_VIEWPORT, savedViewport);
    guestViewSetHostBinding(true);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    const GLboolean depthTest = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean scissorTest = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean blend = glIsEnabled(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glViewport(0, 0, outWidth, outHeight);
    glUseProgram(g_hdTarget.program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_hdTarget.color);
    glUniform1i(g_hdTarget.uTex, 0);
    static const GLfloat kQuad[] = {
        -1.0f, -1.0f, 0.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 1.0f,
    };
    // GLES2 HAS NO CLIENT-SIDE VERTEX ARRAYS.  The quad has to live in a
    // buffer object: glVertexAttribPointer with a null buffer is invalid and
    // the draw produces NOTHING.  MEASURED, run q73 (archive
    // 20261101-030012-eden-rr3-q73-hdverify): with a client-side array every
    // capture came out nearly blank (20 kB for a 1280x720 picture) while the
    // target itself was fine.
    if (g_hdTarget.vbo == 0) {
        glGenBuffers(1, &g_hdTarget.vbo);
        if (g_hdTarget.vbo == 0) {
            glViewport(savedViewport[0], savedViewport[1], savedViewport[2],
                       savedViewport[3]);
            guestViewSetHostBinding(false);
            return;
        }
        glBindBuffer(GL_ARRAY_BUFFER, g_hdTarget.vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
    }
    glBindBuffer(GL_ARRAY_BUFFER, g_hdTarget.vbo);
    glEnableVertexAttribArray(static_cast<GLuint>(g_hdTarget.aPos));
    glEnableVertexAttribArray(static_cast<GLuint>(g_hdTarget.aUV));
    glVertexAttribPointer(static_cast<GLuint>(g_hdTarget.aPos), 2, GL_FLOAT,
                           GL_FALSE, 16, nullptr);
    glVertexAttribPointer(static_cast<GLuint>(g_hdTarget.aUV), 2, GL_FLOAT,
                           GL_FALSE, 16,
                           reinterpret_cast<const void*>(2 * sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(static_cast<GLuint>(g_hdTarget.aPos));
    glDisableVertexAttribArray(static_cast<GLuint>(g_hdTarget.aUV));
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glUseProgram(0);
    if (blend) {
        glEnable(GL_BLEND);
    }
    if (scissorTest) {
        glEnable(GL_SCISSOR_TEST);
    }
    if (depthTest) {
        glEnable(GL_DEPTH_TEST);
    }
    // PUT THE GUEST'S VIEWPORT BACK.  See the note at the top of this
    // function: the blit borrows the viewport for its own quad, and the
    // guest's next frame composites into the target through it.
    glViewport(savedViewport[0], savedViewport[1], savedViewport[2],
               savedViewport[3]);
    guestViewSetHostBinding(false);
}

bool hdTargetActive() {
    return g_hdTarget.ready;
}

// ---------------------------------------------------------------------------
// Host PC sampler: the program counter of the frozen main thread.
//
// Why this instrument exists: Eden's HW.Memory fault lines carry no PC and no
// thread id (by design), the census already proves the main thread is running
// guest code rather than parked in the pthread bridge, and it never issues a
// futex -- so the single missing fact is where the PC actually is.
//
// HOW the read works, and the one trap in it: Horizon exposes no
// "read a running thread's PC". svcGetThreadContext3() is documented by libnx
// as dumping a thread that has been PAUSED by svcSetThreadActivity(). So every
// sample here is stop -> dump -> restart, not a free-running read. If the pause
// is a silent no-op on this host, the dump returns whatever the kernel last
// saved and the histogram is fiction. That is why the control below is
// mandatory: while the main thread has published kSamplerPhaseInGuest it is
// provably inside onViewRenderJNI, so those samples MUST land inside a guest
// image. A control failure invalidates every negative the sampler produces.
//
// Why a HOST thread: the census reporter is a host ::pthread_create and it
// keeps sweeping on Eden while the main thread burns a core, whereas a thread
// created through the guest pthread bridge never leaves svcSleepThread there.
// This is a raw libnx thread, which is further from the guest bridge than that.
// ---------------------------------------------------------------------------

constexpr const char* kSamplerLogPath =
    "sdmc:/switch/rr3-native-rehost.guest-view.log";

// Phase tags published by the main thread, so every sample can be attributed to
// a known region of the frame loop instead of being a naked address.
enum SamplerPhase : uint32_t {
    kSamplerPhasePreLoop = 0,
    kSamplerPhaseFrameLoopHost = 1,
    kSamplerPhaseInGuest = 2,   // main thread is inside onViewRenderJNI
    kSamplerPhasePostGuest = 3, // onViewRenderJNI has returned
    kSamplerPhaseExited = 4,
};
static std::atomic<uint32_t> g_samplerPhase{kSamplerPhasePreLoop};

// The guest's frame counter, published so the host sampler thread can label
// its samples with the frame the guest was on. The guest's frame loop stops
// around frame 120, so a probe that only lived there would have one sample
// and no time series.
//
// DEFINED HERE, next to the sampler state, because the sampler thread is
// ABOVE the menu-gate probe and needs it.
std::atomic<uint64_t> g_guestFrameNumber{0};

struct SamplerImageRange {
    uint64_t base;
    uint64_t bytes;
    char soname[64];
};
static SamplerImageRange g_samplerImages[kGuestStartupMaximumImages];
static uint32_t g_samplerImageCount = 0;
static int g_samplerMainImage = -1;   // index of libRealRacing3.so
static uint64_t g_samplerMainBias = 0; // load bias, so PC -> ELF VA is exact
static bool g_samplerImagesReady = false;

struct SamplerHistogramEntry {
    uint64_t pc;
    uint64_t count;
};

constexpr size_t kSamplerHistogramSlots = 32;
constexpr size_t kSamplerHistogramTop = 8;
constexpr uint64_t kSamplerRawSampleBudget = 16;  // first-N raw dump
constexpr uint64_t kSamplerFlushInterval = 40;    // ~3 s at 75 ms
constexpr int64_t kSamplerIntervalNs = 75000000;  // 75 ms

// 0x3B, not the 0x2C this thread used to be created at. libnx's own header
// (switch/kernel/thread.h:37) says 0x3B "is a special priority on cores 0..2
// that enables preemptive multithreading"; 0x2C is only "the usual priority of
// the main thread" and is NOT time-sliced, so a busy 0x2C thread keeps its core
// and blocks same-or-lower-priority threads even on idle cores. The sampler is
// long-lived and ticks 13 times a second. Grep kDiagnosticThreadPriority.
//
// NOT applied to the victimWorker self-test thread above, which stays at 0x2C
// on purpose: it exists to demonstrate the starvation this priority causes, so
// raising it would destroy the thing it measures.
constexpr int kDiagnosticThreadPriority = 0x3B;

struct SamplerState {
    uint64_t samples;
    uint64_t guestTagged;            // samples taken while in onViewRenderJNI
    uint64_t guestTaggedResident;    // ... of those, inside a guest image
    uint64_t postGuestTagged;
    uint64_t postGuestTaggedResident;
    uint64_t distinctPcs;
    uint64_t notAarch64;
    uint64_t pauseFailures;
    uint64_t contextFailures;
    uint64_t resumeFailures;
    uint32_t pauseResult;
    uint32_t contextResult;
    SamplerHistogramEntry slots[kSamplerHistogramSlots];
};
static SamplerState g_sampler;
static std::atomic<bool> g_samplerRunning{false};
static Thread g_samplerThread;
static bool g_samplerStarted = false;

int samplerResidentImage(uint64_t address) {
    for (uint32_t index = 0; index < g_samplerImageCount; ++index) {
        const SamplerImageRange& image = g_samplerImages[index];
        if (address >= image.base &&
            address < image.base + image.bytes) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

const char* samplerPhaseName(uint32_t phase) {
    switch (phase) {
        case kSamplerPhasePreLoop: return "pre-loop";
        case kSamplerPhaseFrameLoopHost: return "loop-host";
        case kSamplerPhaseInGuest: return "in-guest";
        case kSamplerPhasePostGuest: return "post-guest";
        case kSamplerPhaseExited: return "exited";
        default: return "unknown";
    }
}

void samplerRecord(uint64_t pc) {
    for (size_t slot = 0; slot < kSamplerHistogramSlots; ++slot) {
        if (g_sampler.slots[slot].count == 0) {
            g_sampler.slots[slot].pc = pc;
            g_sampler.slots[slot].count = 1;
            ++g_sampler.distinctPcs;
            return;
        }
        if (g_sampler.slots[slot].pc == pc) {
            ++g_sampler.slots[slot].count;
            return;
        }
    }
    // Histogram full. Fold the overflow into the last slot so the counts still
    // sum to the sample total, and let "32 distinct PCs" be visible in the
    // flush line rather than silently dropping samples.
    ++g_sampler.slots[kSamplerHistogramSlots - 1].count;
}

// Emits the counters plus a top-N PC histogram with each PC attributed to a
// guest image and an exact ELF virtual address. Bounded by construction: one
// line every kSamplerFlushInterval samples, never one line per sample.
void samplerFlush(const char* trigger, bool includeHistogram) {
    char head[320];
    __builtin_snprintf(head, sizeof(head),
        "trigger=%s samples=%llu phase=%s control_in_guest=%llu/%llu"
        " control_post_guest_resident=%llu/%llu distinct=%llu notA64=%llu"
        " pauseFail=%llu ctxFail=%llu resumeFail=%llu pauseRes=0x%x ctxRes=0x%x"
        " images=%u mainBias=0x%llx",
        trigger,
        (unsigned long long)g_sampler.samples,
        samplerPhaseName(g_samplerPhase.load(std::memory_order_relaxed)),
        (unsigned long long)g_sampler.guestTaggedResident,
        (unsigned long long)g_sampler.guestTagged,
        (unsigned long long)g_sampler.postGuestTaggedResident,
        (unsigned long long)g_sampler.postGuestTagged,
        (unsigned long long)g_sampler.distinctPcs,
        (unsigned long long)g_sampler.notAarch64,
        (unsigned long long)g_sampler.pauseFailures,
        (unsigned long long)g_sampler.contextFailures,
        (unsigned long long)g_sampler.resumeFailures,
        (unsigned)g_sampler.pauseResult, (unsigned)g_sampler.contextResult,
        (unsigned)g_samplerImageCount,
        (unsigned long long)g_samplerMainBias);

    char tail[560];
    size_t tailUsed = 0;
    tail[0] = '\0';
    if (includeHistogram) {
        SamplerHistogramEntry sorted[kSamplerHistogramSlots];
        std::memcpy(sorted, g_sampler.slots, sizeof(sorted));
        for (size_t a = 0; a < kSamplerHistogramSlots; ++a) {
            size_t best = a;
            for (size_t b = a + 1; b < kSamplerHistogramSlots; ++b) {
                if (sorted[b].count > sorted[best].count) {
                    best = b;
                }
            }
            const SamplerHistogramEntry swap = sorted[a];
            sorted[a] = sorted[best];
            sorted[best] = swap;
        }
        for (size_t rank = 0; rank < kSamplerHistogramTop; ++rank) {
            if (sorted[rank].count == 0) {
                break;
            }
            const uint64_t pc = sorted[rank].pc;
            const int image = samplerResidentImage(pc);
            char entry[160];
            // The ELF VA is pc - loadBias, not pc - rangeStart: the two differ
            // if executableStart() is page-rounded away from the load bias, and
            // only the load-bias form is the address Ghidra and the known
            // anchors speak in.
            const bool haveElfVa = image >= 0 && g_samplerMainBias != 0 &&
                                   static_cast<int>(image) == g_samplerMainImage;
            __builtin_snprintf(entry, sizeof(entry),
                " #%zu pc=0x%llx img=%d soname=%s elfva=0x%llx n=%llu",
                rank, (unsigned long long)pc, image,
                image >= 0 ? g_samplerImages[image].soname : "host",
                (unsigned long long)(haveElfVa ? pc - g_samplerMainBias : 0ULL),
                (unsigned long long)sorted[rank].count);
            const size_t entryLength = std::strlen(entry);
            if (tailUsed + entryLength + 1 >= sizeof(tail)) {
                break;
            }
            std::memcpy(tail + tailUsed, entry, entryLength + 1);
            tailUsed += entryLength;
        }
    }

    char diag[900];
    __builtin_snprintf(diag, sizeof(diag), "%s%s", head, tail);
    appendGuestBootLine(kSamplerLogPath, "sampler-flush", 320, 0, diag);
}

// ---------------------------------------------------------------------------
// Guest-independent positive control for svcGetThreadContext3.
//
// A first run on Eden returned Result 0 from both svcSetThreadActivity and
// svcGetThreadContext3 and a bit-identical ThreadContext on every one of 1480
// samples spanning 110 s -- including a window where the main thread provably
// executed different code -- with pc pinned to the constant 0x4. So the
// question that decides whether ANY cross-thread context read can work here is
// not "is the guest main thread special" but "does this syscall produce a live
// PC for anyone at all".
//
// This control answers that without the guest in the picture: a host thread we
// create ourselves, parked in svcSleepThread, dumped three ways. If a sane PC
// comes back the mechanism works and the main thread is the anomaly; if pc is
// 0x4 again, the syscall is not implemented and the whole class of approach is
// dead on this emulator.
// ---------------------------------------------------------------------------
static std::atomic<bool> g_victimRuns{true};
static volatile uint64_t g_victimCounter = 0;
static Thread g_victimThread;
static bool g_victimStarted = false;

// noinline so the spin has a real, dumpable call site of its own.
__attribute__((noinline)) uint64_t victimSpinStep(uint64_t value) {
    g_victimCounter += value;
    for (int i = 0; i < 4000; ++i) {
        g_victimCounter += static_cast<uint64_t>(i);
    }
    return g_victimCounter;
}

// A RUNNING thread, not a sleeping one. The first self-test used a thread
// parked in svcSleepThread, which only proves that dumping a *blocked* thread
// works. It leaves open whether pausing actually suspends a thread that is
// mid-instruction-stream -- and that is the only case the frozen main thread
// is in. A monotonic counter sampled either side of each dump proves the
// thread really made progress between dumps.
//
// It yields every iteration, and that is not politeness: a variant that spun
// with no svcSleepThread at all produced ZERO sampler output and ZERO
// self-test lines across a 120 s run -- the spinning guest thread starved the
// main thread and the sampler thread on Eden, so not even the control could
// report. Yielding keeps the counter meaningful without starving anyone. The
// cost is that the "pause a thread that is genuinely mid-instruction" case
// remains untested on this emulator.
void victimWorker(void* opaque) {
    (void)opaque;
    uint64_t value = 1;
    while (g_victimRuns.load(std::memory_order_relaxed)) {
        value = victimSpinStep(value);
        svcSleepThread(20000000);
    }
}

void runSamplerSelfTest() {
    if (g_victimStarted) {
        return;
    }
    g_victimStarted = true;
    if (R_FAILED(threadCreate(&g_victimThread, victimWorker, nullptr, nullptr,
                              0x4000, 0x2C, -2))) {
        appendGuestBootLine(kSamplerLogPath, "sampler-selftest-thread-fail",
                            328, 0, "threadCreate failed for the control thread");
        return;
    }
    threadStart(&g_victimThread);
    // Let it reach svcSleepThread so the dump is of a blocked thread.
    svcSleepThread(200000000);
    const Handle victim = g_victimThread.handle;

    // A: dump with NO pause. Real Horizon must refuse a running thread.
    {
        ThreadContext context;
        std::memset(&context, 0, sizeof(context));
        const Result result = svcGetThreadContext3(&context, victim);
        char diag[224];
        __builtin_snprintf(diag, sizeof(diag),
            "probe=no-pause res=0x%x pc=0x%llx lr=0x%llx sp=0x%llx x0=0x%llx"
            " psr=0x%x a64=%d verdict=%s",
            (unsigned)result, (unsigned long long)context.pc.x,
            (unsigned long long)context.lr, (unsigned long long)context.sp,
            (unsigned long long)context.cpu_gprs[0].x, (unsigned)context.psr,
            threadContextIsAArch64(&context) ? 1 : 0,
            R_FAILED(result) ? "kernel-correctly-refused"
                             : "ACCEPTED-UNPAUSED-THREAD");
        appendGuestBootLine(kSamplerLogPath, "sampler-selftest-a", 328, 0, diag);
    }
    // B: pause -> dump -> resume, four times, 100 ms apart, against a thread
    // that is demonstrably running (see the counter in each line). A mechanism
    // that suspends a running thread must return a plausible NRO PC, and that
    // PC must move between rounds.
    for (int round = 0; round < 4; ++round) {
        const uint64_t before = g_victimCounter;
        const Result pauseResult =
            svcSetThreadActivity(victim, ThreadActivity_Paused);
        ThreadContext context;
        std::memset(&context, 0, sizeof(context));
        const Result contextResult = svcGetThreadContext3(&context, victim);
        const Result resumeResult =
            svcSetThreadActivity(victim, ThreadActivity_Runnable);
        const uint64_t after = g_victimCounter;
        char diag[288];
        __builtin_snprintf(diag, sizeof(diag),
            "round=%d pauseRes=0x%x ctxRes=0x%x resumeRes=0x%x pc=0x%llx"
            " lr=0x%llx sp=0x%llx x0=0x%llx psr=0x%x"
            " counterBefore=%llu counterAfter=%llu advanced=%llu",
            round, (unsigned)pauseResult, (unsigned)contextResult,
            (unsigned)resumeResult, (unsigned long long)context.pc.x,
            (unsigned long long)context.lr, (unsigned long long)context.sp,
            (unsigned long long)context.cpu_gprs[0].x, (unsigned)context.psr,
            (unsigned long long)before, (unsigned long long)after,
            (unsigned long long)(after - before));
        appendGuestBootLine(kSamplerLogPath, "sampler-selftest-b", 328,
                            static_cast<unsigned long long>(round), diag);
        svcSleepThread(100000000);
    }
    g_victimRuns.store(false, std::memory_order_relaxed);
    threadWaitForExit(&g_victimThread);
    threadClose(&g_victimThread);
}

// The 75 ms tick's wait, swapped from svcSleepThread to the pair the detached
// reaper already blocks on (pthread_bridge.cpp:3989). Same primitive as
// victimWorker's control measured against it, so there is nothing new to
// trust. In 20261004-030501-pump-before this thread logged "sampler-start" and
// then produced zero sampler-record and zero sampler-flush lines, while
// sampler-selftest-b's four rounds on the main thread completed -- the tick
// never woke.
//
// libnx Mutex + CondVar, NOT std::mutex. Host-only: created by threadCreate at
// line 833 and never entered from a guest call path, so the "no std::mutex on a
// guest-visible path" rule is not engaged.
Mutex g_samplerWaitLock{};
CondVar g_samplerWait{};

// One-shot, second iteration only. The sampler's own sampler-flush output is
// every 40 ticks (~3 s), which is far too late to tell a working wait from a
// dead one on a 150 s run: this line is the fast, bounded answer.
std::atomic<bool> g_samplerWakeReported{false};

// The download-phase gate probe. Defined far below, next to the rest of the
// download-phase code; declared here because the sampler thread below is
// its only caller and it runs BEFORE the definition.
void pollDownloadPhaseGate();

// The menu-gate probe. Same reason: the sampler thread below calls it and it
// is defined far below, next to the gate's own disassembly.
void sampleMenuGateTerms(uint64_t frames, const char* carrier);

// The MENU-ASSET gate probe. Same reason, and it is called from inside
// sampleMenuGateTerms so that both carriers -- the guest's 240-frame tick and
// the host sampler -- carry it.
void sampleMenuAssetGateTerms(uint64_t frames, const char* carrier);

// The guest's cc::ImageResManager resolution list, and the two ends of the
// menu chain (the RookieChampionshipManager pointer and the Cloudcell's
// +0x4c1 byte). Defined in guest_res_probe.cpp; the header is included at the
// top of this file so the two declarations cannot drift.

void samplerWorker(void* opaque) {
    const Handle target = static_cast<Handle>(reinterpret_cast<uintptr_t>(opaque));
    uint64_t sinceFlush = 0;
    // cntpct_el0 ticks, scaled to ns below; see the same pattern in
    // jni_bridge.cpp's alertPumpWorker.
    const uint64_t firstTick = armGetSystemTick();
    unsigned long long ticks = 0;
    while (g_samplerRunning.load(std::memory_order_relaxed)) {
        ++ticks;
        // A/B, 2026-10-04. DEFAULT IS SLEEP, NOT CONDVAR-WAIT.
        //
        // NOT a fix for the missing records, and the reason matters. A first
        // version of this comment claimed condvarWaitTimeout never expires on
        // Eden. That was wrong: 20261004-075251-alertpumpfix already logged
        // "sampler-wake iters=2 interval_ns=150907708" with the condvar in
        // place. What is true is weaker and messier -- the wait is
        // UNRELIABLE. The alert pump, on byte-identical code, went wait-result
        // 0 -> 1 between two consecutive runs. A tick that fires sometimes is
        // worse for diagnosis than one that never fires, because the run that
        // happens to work reads as a fix.
        //
        // The switch stays, and not as a fix: g_samplerWait has no signaler
        // anywhere, so the Mutex + CondVar guard no invariant and the tick is a
        // sleep wearing a lock. svcSleepThread says exactly that. jni_bridge.cpp's
        // alertPumpWorker now uses the same primitive, so one grep compares them.
        //
        // THE ACTUAL BLOCKER is measured by sampler-selftest-b, and it is not a
        // wait at all. That self-test pauses a victim thread, reads its context
        // and resumes it:
        //
        //   pauseRes=0x0 ctxRes=0x0 resumeRes=0x0 pc=0x80cf8a18 lr=0x807c8d44
        //   counterBefore=8181954512 counterAfter=8181954512 advanced=0
        //
        // The pause works -- advanced=0 -- and every syscall returns success.
        // But pc=0x80cf8a18 is identical across every round and is a host-NRO
        // address, i.e. the READER's own program counter. svcGetThreadContext3
        // does not deliver another thread's ARM64 context under Eden. That is
        // why every census-pc line reads pc_img=host-nro / pc_elfva=n/a, and it
        // is not fixable from this side. Real hardware is the only path left.
#ifndef RR3_SAMPLER_CONDVAR
#define RR3_SAMPLER_CONDVAR 0
#endif
        if (RR3_SAMPLER_CONDVAR) {
            mutexLock(&g_samplerWaitLock);
            // 0xEA01 on timeout is expected and ignored: pure tick, no wakeup to
            // lose.
            (void)condvarWaitTimeout(&g_samplerWait, &g_samplerWaitLock,
                                     static_cast<s64>(kSamplerIntervalNs));
            mutexUnlock(&g_samplerWaitLock);
        } else {
            svcSleepThread(static_cast<s64>(kSamplerIntervalNs));
        }
        if (ticks == 2 && !g_samplerWakeReported.exchange(true)) {
            const uint64_t freq = armGetSystemTickFreq();
            const uint64_t intervalNs =
                (armGetSystemTick() - firstTick) * 1000000000ULL /
                (freq != 0 ? freq : 1);
            char diag[160];
            __builtin_snprintf(diag, sizeof(diag),
                "iters=%llu interval_ns=%llu target_ns=%lld"
                " prim=condvarWaitTimeout",
                ticks, (unsigned long long)intervalNs,
                (long long)kSamplerIntervalNs);
            appendGuestBootLine(kSamplerLogPath, "sampler-wake", 329,
                                static_cast<unsigned long long>(ticks), diag);
        }
        if (!g_samplerRunning.load(std::memory_order_relaxed)) {
            break;
        }
        // The download-phase gate probe, on this thread.
        //
        // MOVED HERE 2026-10-20, off the render frame loop. The frame loop
        // dies at frame 2 in the collapsed run, so a probe living there
        // samples ONCE and its single reading cannot tell "the
        // AssetDownloadService was never created" from "the probe stopped
        // sampling before the service was created". This thread is a raw
        // libnx threadCreate thread -- not a guest pthread thread, which
        // never gets scheduled out of svcSleepThread on Eden -- and it
        // demonstrably keeps running after the frame loop is gone (the
        // 20261020-171259-eden-loopboth archive has 88 `phase=sampler-flush`
        // lines, the last at the very end of a 300 s run whose frame loop
        // stopped at frame 2).
        //
        // The probe's own 1 s heartbeat decides what it writes, so calling
        // it on every 75 ms tick is safe and costs one comparison.
        //
        // Placement: BEFORE the pause round trip, so the gate is read while
        // the guest thread is still running rather than while it is paused.
        // The probe only READS guest memory, and every read is guarded
        // (guestImageContains for image-relative addresses, and for the
        // pointer-chased heap ones a plausibility gate PLUS an
        // svcQueryMemory readability check), so a concurrent guest cannot
        // turn it into a fault.
        pollDownloadPhaseGate();
        // The menu gate, all four terms, on the same carrier.
        //
        // The frame loop is the wrong place for this ALONE: it stops around
        // frame 120, so a probe that lives only there samples once, at frame
        // 0, before the guest's Cloudcell exists. This thread keeps ticking
        // after the frame loop is gone, so the four terms are observed over
        // TIME -- and each sample carries the guest's own frame number, so
        // the reader can still say which part of the run it describes.
        sampleMenuGateTerms(g_guestFrameNumber.load(std::memory_order_relaxed),
                            "sampler");
        // The guest's own GUI-resolution list, on the same carrier. The
        // list is built once, during the guest's init, so a time series is
        // what says whether it was EVER populated -- and the same line
        // carries the RookieChampionshipManager pointer and the Cloudcell's
        // +0x4c1 byte, so one line answers the whole chain.
        sampleImageResList(g_guestFrameNumber.load(std::memory_order_relaxed),
                           "sampler");
        const Result pauseResult =
            svcSetThreadActivity(target, ThreadActivity_Paused);
        if (R_FAILED(pauseResult)) {
            if (g_sampler.pauseFailures == 0) {
                g_sampler.pauseResult = static_cast<uint32_t>(pauseResult);
                char diag[224];
                __builtin_snprintf(diag, sizeof(diag),
                    "svcSetThreadActivity(Paused) failed res=0x%x handle=0x%x"
                    " -- PLATFORM FACT: another thread's registers are not"
                    " readable through this path here, sampler cannot work",
                    (unsigned)pauseResult, (unsigned)target);
                appendGuestBootLine(kSamplerLogPath, "sampler-cap-fail-pause",
                                    321, 0, diag);
            }
            ++g_sampler.pauseFailures;
            continue;
        }
        ThreadContext context;
        std::memset(&context, 0, sizeof(context));
        const Result contextResult = svcGetThreadContext3(&context, target);
        const Result resumeResult =
            svcSetThreadActivity(target, ThreadActivity_Runnable);
        if (R_FAILED(resumeResult)) {
            // The target is paused and we could not restart it. Say so loudly;
            // it is the one failure that turns "stuck" into "wedged".
            if (g_sampler.resumeFailures == 0) {
                char diag[192];
                __builtin_snprintf(diag, sizeof(diag),
                    "svcSetThreadActivity(Runnable) failed res=0x%x"
                    " -- target left PAUSED, sampler stopping",
                    (unsigned)resumeResult);
                appendGuestBootLine(kSamplerLogPath, "sampler-resume-fail",
                                    322, 0, diag);
            }
            ++g_sampler.resumeFailures;
            g_samplerRunning.store(false, std::memory_order_relaxed);
            break;
        }
        if (R_FAILED(contextResult)) {
            if (g_sampler.contextFailures == 0) {
                g_sampler.contextResult = static_cast<uint32_t>(contextResult);
                char diag[160];
                __builtin_snprintf(diag, sizeof(diag),
                    "svcGetThreadContext3 failed res=0x%x handle=0x%x",
                    (unsigned)contextResult, (unsigned)target);
                appendGuestBootLine(kSamplerLogPath, "sampler-cap-fail-ctx",
                                    323, 0, diag);
            }
            ++g_sampler.contextFailures;
            continue;
        }

        ++g_sampler.samples;
        const uint32_t phase = g_samplerPhase.load(std::memory_order_relaxed);
        const uint64_t pc = context.pc.x;
        const int image = samplerResidentImage(pc);
        if (phase == kSamplerPhaseInGuest) {
            ++g_sampler.guestTagged;
            if (image >= 0) {
                ++g_sampler.guestTaggedResident;
            }
        }
        else if (phase == kSamplerPhasePostGuest) {
            ++g_sampler.postGuestTagged;
            if (image >= 0) {
                ++g_sampler.postGuestTaggedResident;
            }
        }
        if (!threadContextIsAArch64(&context)) {
            ++g_sampler.notAarch64;
        }

        // First N raw samples, unconditionally. A histogram cannot distinguish
        // "the target is stuck here" from "the sampler is stuck", so the raw
        // registers are on disk before any aggregate is trusted.
        if (g_sampler.samples <= kSamplerRawSampleBudget) {
            char diag[384];
            __builtin_snprintf(diag, sizeof(diag),
                "i=%llu phase=%s pc=0x%llx img=%d elfva=0x%llx lr=0x%llx"
                " sp=0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx"
                " psr=0x%x a64=%d",
                (unsigned long long)g_sampler.samples, samplerPhaseName(phase),
                (unsigned long long)pc, image,
                (unsigned long long)(image >= 0 && g_samplerMainBias != 0 &&
                                     static_cast<int>(image) == g_samplerMainImage
                                         ? pc - g_samplerMainBias
                                         : 0ULL),
                (unsigned long long)context.lr, (unsigned long long)context.sp,
                (unsigned long long)context.cpu_gprs[0].x,
                (unsigned long long)context.cpu_gprs[1].x,
                (unsigned long long)context.cpu_gprs[2].x,
                (unsigned long long)context.cpu_gprs[3].x,
                (unsigned)context.psr,
                threadContextIsAArch64(&context) ? 1 : 0);
            appendGuestBootLine(kSamplerLogPath, "sample-raw", 324, 0, diag);
        }

        samplerRecord(pc);
        if (++sinceFlush >= kSamplerFlushInterval) {
            sinceFlush = 0;
            samplerFlush("periodic", true);
        }
    }
    samplerFlush("stop", true);
}

void startGuestPcSampler() {
    if (g_samplerStarted) {
        return;
    }
    // "Inside guest code" needs a definition, and the startup plan is the only
    // in-process source of the images' runtime [base, base+bytes). The rebase:
    // lines in the same log give newBias per image; the sampler-start line
    // below is what proves the two agree.
    const GuestStartupPlan plan = captureGuestStartupPlan();
    g_samplerImageCount = 0;
    g_samplerMainImage = -1;
    g_samplerMainBias = resolveMainImageLoadBias();
    if (plan.available) {
        const uint32_t count =
            plan.imageCount < kGuestStartupMaximumImages
                ? static_cast<uint32_t>(plan.imageCount)
                : static_cast<uint32_t>(kGuestStartupMaximumImages);
        for (uint32_t order = 0; order < count; ++order) {
            const GuestStartupImage& image = plan.images[order];
            if (image.base == 0 || image.imageBytes == 0 ||
                g_samplerImageCount >= kGuestStartupMaximumImages) {
                continue;
            }
            SamplerImageRange& range = g_samplerImages[g_samplerImageCount];
            range.base = image.base;
            range.bytes = image.imageBytes;
            std::snprintf(range.soname, sizeof(range.soname), "%s", image.soname);
            if (std::strstr(range.soname, "RealRacing3") != nullptr) {
                g_samplerMainImage = static_cast<int>(g_samplerImageCount);
            }
            ++g_samplerImageCount;
        }
        g_samplerImagesReady = g_samplerImageCount != 0;
    }

    char diag[192];
    __builtin_snprintf(diag, sizeof(diag),
        "planAvailable=%d images=%u ready=%d mainImage=%d mainBias=0x%llx"
        " mainHandle=0x%x intervalNs=%lld",
        plan.available ? 1 : 0, (unsigned)g_samplerImageCount,
        g_samplerImagesReady ? 1 : 0, g_samplerMainImage,
        (unsigned long long)g_samplerMainBias,
        (unsigned)threadGetCurHandle(), (long long)kSamplerIntervalNs);
    appendGuestBootLine(kSamplerLogPath, "sampler-start", 325, 0, diag);
    for (uint32_t index = 0; index < g_samplerImageCount; ++index) {
        const SamplerImageRange& range = g_samplerImages[index];
        char line[224];
        __builtin_snprintf(line, sizeof(line),
            "idx=%u soname=%s base=0x%llx bytes=0x%llx end=0x%llx",
            (unsigned)index, range.soname, (unsigned long long)range.base,
            (unsigned long long)range.bytes,
            (unsigned long long)(range.base + range.bytes));
        appendGuestBootLine(kSamplerLogPath, "sampler-image", 325,
                            static_cast<unsigned long long>(index), line);
    }

    g_samplerRunning.store(true, std::memory_order_relaxed);
    // Note: svcSetThreadActivity/svcGetThreadContext3 are called directly on
    // the main thread's Handle rather than through libnx's threadPause/
    // threadResume, which take a Thread* that only exists for threads this
    // file created. The Handle is the kernel object the syscalls need.
    const Result createResult = threadCreate(
        &g_samplerThread, samplerWorker,
        reinterpret_cast<void*>(static_cast<uintptr_t>(threadGetCurHandle())),
        nullptr, 0x8000, kDiagnosticThreadPriority, -2 /* default core */);
    if (R_FAILED(createResult)) {
        g_samplerRunning.store(false, std::memory_order_relaxed);
        char line[96];
        __builtin_snprintf(line, sizeof(line), "threadCreate failed res=0x%x",
                           (unsigned)createResult);
        appendGuestBootLine(kSamplerLogPath, "sampler-thread-create-fail",
                            326, 0, line);
        return;
    }
    const Result started = threadStart(&g_samplerThread);
    if (R_FAILED(started)) {
        g_samplerRunning.store(false, std::memory_order_relaxed);
        threadClose(&g_samplerThread);
        return;
    }
    g_samplerStarted = true;
}

void stopGuestPcSampler() {
    if (!g_samplerStarted) {
        return;
    }
    g_samplerRunning.store(false, std::memory_order_relaxed);
    threadWaitForExit(&g_samplerThread);
    threadClose(&g_samplerThread);
    g_samplerStarted = false;

    // The verdict, stated as a verdict. Thresholds are deliberately modest:
    // >=4 in-guest samples, >=2 distinct PCs (a stale/frozen dump has 1), and
    // >=50% of in-guest samples resident in a guest image. Anything less and
    // the histogram above is not evidence.
    const uint64_t guestPct = g_sampler.guestTagged != 0
        ? g_sampler.guestTaggedResident * 100ULL / g_sampler.guestTagged
        : 0ULL;
    const bool controlPass =
        g_samplerImagesReady && g_sampler.samples > 0 &&
        g_sampler.guestTagged >= 4 && g_sampler.distinctPcs >= 2 &&
        guestPct >= 50 && g_sampler.pauseFailures == 0 &&
        g_sampler.contextFailures == 0;
    char diag[288];
    __builtin_snprintf(diag, sizeof(diag),
        "control=%s imagesReady=%d samples=%llu inGuestResident=%llu/%llu"
        " (%llu%%) postGuestResident=%llu/%llu distinctPcs=%llu"
        " pauseFail=%llu ctxFail=%llu resumeFail=%llu notA64=%llu",
        controlPass ? "PASS" : "FAIL", g_samplerImagesReady ? 1 : 0,
        (unsigned long long)g_sampler.samples,
        (unsigned long long)g_sampler.guestTaggedResident,
        (unsigned long long)g_sampler.guestTagged, (unsigned long long)guestPct,
        (unsigned long long)g_sampler.postGuestTaggedResident,
        (unsigned long long)g_sampler.postGuestTagged,
        (unsigned long long)g_sampler.distinctPcs,
        (unsigned long long)g_sampler.pauseFailures,
        (unsigned long long)g_sampler.contextFailures,
        (unsigned long long)g_sampler.resumeFailures,
        (unsigned long long)g_sampler.notAarch64);
    appendGuestBootLine(kSamplerLogPath, "sampler-control", 327, 0, diag);
}

// The frame loop's exit was, until now, invisible in the log. The swap-failure
// path called recordEglFailure(), which only stores probe.eglError and writes
// nothing, and then `break`ed -- so "the loop ended" and "the loop was never
// entered again" looked identical. That is the same silent-failure class that
// cost a day in multi_dso_linker.cpp, so every exit path now names itself
// before it leaves the loop.
const char* g_frameLoopExitReason = "flag-cleared";

void logFrameLoopExit(const char* reason, const char* site, uint64_t frames,
                      const GuestViewProbe& probe, uintptr_t renderTarget) {
    const GuestViewGlStats stats = guestViewGlStats();
    char diag[288];
    __builtin_snprintf(diag, sizeof(diag),
        "reason=%s site=%s frames=%llu swapped=%d eglError=0x%x"
        " renderTarget=0x%llx liveThreads=%u clears=%u drawArrays=%u"
        " drawElements=%u texImg=%u",
        reason != nullptr ? reason : "unknown",
        site != nullptr ? site : "unknown",
        (unsigned long long)frames, probe.swapped ? 1 : 0, (unsigned)probe.eglError,
        (unsigned long long)renderTarget, (unsigned)guestPthreadLiveCount(),
        (unsigned)stats.clears, (unsigned)stats.drawArrays,
        (unsigned)stats.drawElements, (unsigned)stats.texImage2D);
    appendGuestBootLine(kSamplerLogPath, "frame-loop-exit", 330, 0, diag);
}

// Ghidra DAT_02097030 is the ndActivity singleton pointer, stored at a fixed
// offset from the onViewRenderJNI export (both live in libRealRacing3.so).
// Ghidra addresses for this image are 0x00100000 above the ELF VAs used at
// runtime, so the delta below is (0x02097030 - 0x013B3614).
constexpr uint64_t kActivitySingletonDeltaFromRenderExport = 0x00CE3A1CULL;

struct GuestActivitySnapshot {
    bool valid{};
    uintptr_t activity{};
    uintptr_t engine{};
    uintptr_t container{};
    uintptr_t renderer{};
    uint8_t glObjectsCreated;   // +0x4a4
    uint8_t landscapeApplied;   // +0x4a5
    uint8_t isLandscape;        // +0x4a6
    uint8_t paused;             // +0x4d0
    uint8_t flag4d1;
    uint8_t engineReady;        // engine+0xa
    uint8_t containerActive;    // container+0xa 閿?gates FUN_013b43a0/013b4448
    uint8_t containerReady;     // container+0x20 閿?gates FUN_013b4940
    uint8_t splashExit;         // renderer+0x1f5a9 閿?splash閳姦enu trigger
    uint8_t splashFlagAb;       // renderer+0x1f5ab
    uint8_t splashFlagAc;       // renderer+0x1f5ac
    uint8_t renderer120;        // renderer+0x120
    uint8_t renderer38c;        // renderer+0x38c 閿?early-return when !=0
    uint64_t containerQ0;       // *container 閿?vtable or first field
    uint64_t containerQ1;
    uint64_t containerQ2;
    int32_t width;              // +0x4a8
    int32_t height;             // +0x4ac
    int32_t width2;             // +0x4b0  -- render-head.py: cmp w1,w8 on 0x4a8/0x4b0
    int32_t height2;            // +0x4b4  -- render-head.py: cmp w8,w9 on 0x4ac/0x4b4
    int32_t frameCounter;       // +0x4d4  -- ++'d only when BOTH pairs differ AND +0x4d1
    int32_t frameState;         // +0x4d8
    int32_t splashFrames;       // +0x4dc
};

// Ghidra DAT_020b2688 is the engine pointer used by the render loop
// (vtable+0x38 time, +0xa landscape-ready flag). Same image as the activity
// singleton; delta from onViewRenderJNI = 0x020b2688 - 0x013b3614.
constexpr uint64_t kEngineSingletonDeltaFromRenderExport = 0x00CFF074ULL;

// onViewRenderJNI (ELVVA 0x12b3614) loads its argument like this:
//
//   0x12b3614: adrp x8, #0x1f6e000
//   0x12b3618: ldr  x8, [x8, #0x540]     <- slot at ELVVA 0x1f6e540
//   0x12b361c: ldr  x0, [x8]             <- x0 = that object's first word
//   0x12b3620: cbz  x0, #0x12b3628
//   0x12b3624: b    #0x12aea7c           <- tail call, x0 unchanged
//
// So the object the render function receives is *(*(0x1f6e540)), which is NOT
// the slot kEngineSingletonDeltaFromRenderExport names: that one resolves to
// 0x1fb2688, 0x3a148 higher. Both are in the same image segment, so neither
// address is obviously the wrong one, and "they are the the same object" has
// been assumed rather than checked -- the fields printed off the other slot do
// look sane (width 1280, height 720, aspect 1.0f), which is exactly what lets
// an unchecked assumption survive. These deltas are computed, never hand-added:
// 0x1f6e540 - 0x12b3614 = 0x00cbaf2c. Two hand-computed versions of that one
// subtraction were both wrong before it was finally computed.
constexpr uint64_t kRenderArgSingletonDeltaFromRenderExport = 0x00CBAF2CULL;

GuestActivitySnapshot readGuestActivitySnapshot(uintptr_t renderExport) {
    GuestActivitySnapshot snap{};
    if (renderExport == 0) {
        return snap;
    }
    const uintptr_t singletonSlot =
        renderExport + kActivitySingletonDeltaFromRenderExport;
    const uintptr_t activity =
        *reinterpret_cast<const uintptr_t*>(singletonSlot);
    if (activity == 0) {
        return snap;
    }
    snap.valid = true;
    snap.activity = activity;
    const volatile uint8_t* bytes =
        reinterpret_cast<const volatile uint8_t*>(activity);
    snap.glObjectsCreated = bytes[0x4a4];
    snap.landscapeApplied = bytes[0x4a5];
    snap.isLandscape = bytes[0x4a6];
    snap.paused = bytes[0x4d0];
    snap.flag4d1 = bytes[0x4d1];
    const volatile int32_t* words =
        reinterpret_cast<const volatile int32_t*>(activity);
    snap.width = words[0x4a8 / 4];
    snap.height = words[0x4ac / 4];
    snap.width2 = words[0x4b0 / 4];
    snap.height2 = words[0x4b4 / 4];
    snap.frameCounter = words[0x4d4 / 4];
    snap.frameState = words[0x4d8 / 4];
    snap.splashFrames = words[0x4dc / 4];
    const uintptr_t engineSlot =
        renderExport + kEngineSingletonDeltaFromRenderExport;
    const uintptr_t engine = *reinterpret_cast<const uintptr_t*>(engineSlot);
    if (engine != 0) {
        snap.engine = engine;
        snap.engineReady = *reinterpret_cast<const volatile uint8_t*>(engine + 0xa);
    }
    // activity+0x58 閿?container (small object with +0xa/+0x20 flags).
    // First qword of container is the large renderer (FUN_013aea7c does
    // lVar12 = **(long**)(activity+0x58)).
    const uintptr_t container =
        *reinterpret_cast<const uintptr_t*>(activity + 0x58);
    if (container != 0) {
        snap.container = container;
        snap.containerActive =
            *reinterpret_cast<const volatile uint8_t*>(container + 0xa);
        snap.containerReady =
            *reinterpret_cast<const volatile uint8_t*>(container + 0x20);
        const volatile uint64_t* qwords =
            reinterpret_cast<const volatile uint64_t*>(container);
        snap.containerQ0 = qwords[0];
        snap.containerQ1 = qwords[1];
        snap.containerQ2 = qwords[2];
        snap.renderer = snap.containerQ0;
        if (snap.renderer != 0) {
            snap.splashExit =
                *reinterpret_cast<const volatile uint8_t*>(snap.renderer + 0x1f5a9);
            snap.splashFlagAb =
                *reinterpret_cast<const volatile uint8_t*>(snap.renderer + 0x1f5ab);
            snap.splashFlagAc =
                *reinterpret_cast<const volatile uint8_t*>(snap.renderer + 0x1f5ac);
            snap.renderer120 =
                *reinterpret_cast<const volatile uint8_t*>(snap.renderer + 0x120);
            snap.renderer38c =
                *reinterpret_cast<const volatile uint8_t*>(snap.renderer + 0x38c);
        }
    }
    return snap;
}

// ---------------------------------------------------------------------------
// Render-call straddle: the state onViewRenderJNI is ABOUT TO CONSUME.
//
// WHY NOT A REGISTER DUMP. Reading the registers of the thread that sits in the
// guest is what the project already tries and it is structurally dead on this
// platform: svcGetThreadContext3 answers with the host NRO's pc for a guest
// thread (5/5 samples pc_img=host-nro), and the census frame walk of a wedged
// thread returns an all-host chain (fpwalk-raw role=stall, [sp+8]=0x810c9a94
// img=host, census-reg-body images=0). So this records the INPUT side of the
// call instead: the arguments as the host passes them, and the guest-owned
// words the render entry dereferences before it issues its first draw. Both are
// readable from this side of the call, with no thread context and no syscall.
//
// WHAT THE GUEST READS FIRST, from the disassembly of this same binary
// (ELF 0x12B3614 == Ghidra 0x13B3614, the kRenderExport):
//
//   0x12b3614  adrp x8,#0x1f6e000 / ldr x8,[x8,#0x540] / ldr x0,[x8]
//   0x12b3620  cbz x0 -> 0x12b3628 (ret)      singleton null -> nothing runs
//   0x12b3624  b 0x12aea7c                    tail call
//
// Two consequences that are easy to get wrong and that this line now records:
// the host's x0 (the JNIEnv) and x1 (the activity jobject) are NEVER read by
// the guest at this entry -- it takes the activity from a global and passes it
// on as x0 -- and the host's w2=2 / w3=0 survive the tail call untouched into
// w23/w22 (0x12aeabc / 0x12aeab4), where they are compared against
// activity+0x4b8 / +0x4bc (0x12aecb4 / 0x12aecc0). So 2 and 0 are a MODE pair
// the guest caches, not a width and a height.
//
// FUN_013aea7c (ELF 0x12aea7c), for frameState == 0 -- the value every archived
// run reports as fstate=0 -- dispatches to 0x12aec2c and walks this chain:
//
//   0x12aec2c  ldrb w8,[x19,#0x4d0]      paused gate (+0x4d2 is the second)
//   0x12aec4c  ldr x8,[x19,#0x58]        container
//   0x12aec50  ldr x0,[x8]               renderer = *container   <-- deref 1
//   0x12aec5c  ldrsw x9,[x19,#0x4a0]     SIGNED 32-bit load used AS AN INDEX
//   0x12aec68  add x9, x19, x9, lsl #2
//   0x12aec6c  str w8,[x9,#0xe0]         store at activity + 4*idx + 0xe0
//   0x12aee24  bl 0x12b4824(container, w=+0x4a8, h=+0x4ac, s0=[+0x4c0])
//                                       the one draw gfx-stats counted
//   0x12aed08  bl 0x12b46f0(x19+0x58)    container+0xa gate, then tail-calls
//                                       0x13bcb5c(renderer)   <-- deref 2
//   0x12aeed8  bl 0x12b4940(container)   container+0x20 gate    <-- deref 3
//
// The same ldrsw/add/str triple runs five times on this path (+0xe0, +0x180,
// +0x2c0, +0x270, +0x310 at 0x12aec6c / 0x12aee10 / 0x12aee74 / 0x12aee98 /
// 0x12aeea8), so activity+0x4a0 is multiplied by a value the snapshot has never
// read: one negative or large word there is five wild stores inside the guest,
// and it is the cheapest single explanation for a wedge that arrives with an
// unmapped-access storm. Whether *container is non-null at all is the second
// thing the snapshot cannot see. Both are read here; everything else on the
// line is a field the run already reports, carried at the same instant so the
// pre line and the post line diff without a second lookup.
//
// Bounded and one-shot by its caller: a relaxed latch fires the pair on the
// first call and never again, so the budget is exactly two lines for the whole
// run. boot_ms is armGetSystemTick()*1000/freq, the same convention as
// censusMillis in pthread_bridge.cpp and the reaper's boot_ms, so the two lines
// are comparable across archives.
//
// The latch, same idiom as g_samplerWakeReported above: one pair for the whole
// run, on the first call, so the budget is two lines and not two per
// iteration. Written only by the render thread and only before the call, so it
// needs no more than a relaxed exchange.
static std::atomic<bool> g_renderStraddleEmitted{false};

int formatRenderCallStraddle(char* out, size_t capacity, const char* side,
                             uintptr_t renderExport, const void* jniEnvironment,
                             const void* activityObject, int arg2,
                             uint32_t arg3) {
    const GuestActivitySnapshot snap = readGuestActivitySnapshot(renderExport);
    const uint64_t freq = armGetSystemTickFreq();
    const uint64_t bootMs =
        armGetSystemTick() * 1000ULL / (freq != 0 ? freq : 1);
    if (!snap.valid) {
        // A null singleton is itself the answer: the guest's own entry would
        // have returned immediately, so say that rather than print zeroes that
        // read as data.
        __builtin_snprintf(out, capacity,
                           "side=%s boot_ms=%llu th=0x%08x render=0x%llx"
                           " env=0x%llx jact=0x%llx a2=%d a3=%u"
                           " valid=0 reason=activity-singleton-null",
                           side, (unsigned long long)bootMs,
                           static_cast<unsigned>(threadGetCurHandle()),
                           (unsigned long long)renderExport,
                           (unsigned long long)(uintptr_t)jniEnvironment,
                           (unsigned long long)(uintptr_t)activityObject,
                           arg2, static_cast<unsigned>(arg3));
        return 0;
    }
    const volatile int32_t* words =
        reinterpret_cast<const volatile int32_t*>(snap.activity);
    const volatile uint8_t* bytes =
        reinterpret_cast<const volatile uint8_t*>(snap.activity);
    const int32_t index4a0 = words[0x4a0 / 4];   // the signed array index
    const int32_t cached4b0 = words[0x4b0 / 4];  // width/height compare chain
    const int32_t cached4b4 = words[0x4b4 / 4];
    const int32_t mode4b8 = words[0x4b8 / 4];    // where the host's 2 is cached
    const int32_t mode4bc = words[0x4bc / 4];    // where the host's 0 is cached
    const uint32_t aspect4c0 =
        static_cast<uint32_t>(words[0x4c0 / 4]); // the s0 float of the draw
    const uint8_t flag4d2 = bytes[0x4d2];         // second paused-branch gate
    const int32_t retry4d4 = words[0x4d4 / 4];   // counter compared against 3
    const int32_t base0088 = words[0x88 / 4];    // time subtrahend at 0x12aec58

    // The object onViewRenderJNI actually hands to FUN_012aea7c, resolved
    // independently of snap.activity so the two can be compared rather than
    // assumed equal. This is the guest's x19, and 0x4fc is the word the render
    // loop's exit test waits to become 4 (cmp #4 / b.ne at 0x12af188), so these
    // are the numbers the wedge is actually waiting on. Read only, and only
    // after the holder and the pointer itself are both non-null: this runs on
    // the guest-visible render path, where a bad dereference is exactly the
    // failure being hunted. SENTINEL_ marks "not read", never 0, so a real
    // stored -1 is distinguishable from a slot we never got to.
    constexpr int32_t kTierUnread = static_cast<int32_t>(0x5eed0000);
    uintptr_t renderArg = 0;
    if (renderExport != 0) {
        const uintptr_t holder = *reinterpret_cast<const uintptr_t*>(
            renderExport + kRenderArgSingletonDeltaFromRenderExport);
        if (holder != 0) {
            renderArg = *reinterpret_cast<const uintptr_t*>(holder);
        }
    }
    int32_t tier4fc = kTierUnread;
    int32_t parsed500 = kTierUnread;
    // Bytes on the same object, each one an actual branch in the code rather
    // than a field we happened to find useful. 0x4a4 selects between the two
    // arms of 0x12ad504 (one sets w1 = -1 at 0x12ad604), 0x4a6 short-circuits
    // the whole frame at 0x12aeaa8, 0x50c is the flag 0x12afaa0 clears and
    // re-tests, 0x50d gates the usleep at 0x12af0a0. Printed as 0/1/other so
    // "never read" and "read zero" cannot be confused again.
    uint32_t b4a4 = kTierUnread, b4a6 = kTierUnread;
    uint32_t b50c = kTierUnread, b50d = kTierUnread;
    uint32_t w4c8 = kTierUnread;

    // Reachability first, then the one address that matters. Walking the CFG
    // from the fall-through of the frameState==0 arm (0x12aec2c) reaches 287 of
    // 567 instructions and makes exactly ONE PLT call: __stack_chk_fail, which
    // three archived runs show is never reached (bionicStackChkFail already
    // logs). So this path cannot be blocking in any host-side import. Of its 27
    // internal calls, 0x10b2f5c appears TEN times -- it is the vtable thunk
    // `ldr x1,[x8,#0x38]; br x1`, and its receiver is loaded at 0x12aec4c from
    // [rend+0x58]. A thunk is 24 bytes and has no loop of its own, so the
    // stall, if it is in guest code at all, is in whatever that slot points at.
    //
    // Which is why we read the slot instead of guessing. slot38 is the actual
    // target of ten separate call sites on the live path; its value, minus the
    // image bias, is the ELF address to disassemble. Read-only, two hops of
    // null checks, no allocation, no lock. If it reads back kTierUnread the
    // object graph is not there and the assumption is wrong -- which is
    // exactly what the sentinel is for.
    uint64_t slot38 = kTierUnread;
    if (renderArg != 0) {
        const uintptr_t engine =
            *reinterpret_cast<const uintptr_t*>(renderArg + 0x58);
        if (engine != 0) {
            const uintptr_t obj =
                *reinterpret_cast<const uintptr_t*>(engine);
            if (obj != 0) {
                const uintptr_t vtable =
                    *reinterpret_cast<const uintptr_t*>(obj);
                if (vtable != 0) {
                    slot38 = *reinterpret_cast<const uintptr_t*>(vtable + 0x38);
                }
            }
        }
    }
    if (renderArg != 0) {
        const volatile int32_t* tier =
            reinterpret_cast<const volatile int32_t*>(renderArg);
        const volatile uint8_t* rb =
            reinterpret_cast<const volatile uint8_t*>(renderArg);
        tier4fc = tier[0x4fc / 4];
        parsed500 = tier[0x500 / 4];
        b4a4 = rb[0x4a4];
        b4a6 = rb[0x4a6];
        b50c = rb[0x50c];
        b50d = rb[0x50d];
        w4c8 = static_cast<uint32_t>(tier[0x4c8 / 4]);
    }
    __builtin_snprintf(
        out, capacity,
        "side=%s boot_ms=%llu th=0x%08x render=0x%llx env=0x%llx jact=0x%llx"
        " a2=%d a3=%u valid=1 act=0x%llx c58=0x%llx rend=0x%llx"
        " idx4a0=%d w=%d h=%d asp4c0=0x%08x b0=%d b4=%d b8=%d bc=%d"
        " d2=%u d4=%d t88=%d fs=%d sf=%d p4d0=%u d1=%u ca=%u c20=%u"
        " r120=%u r38c=%u sa9=%u sab=%u sac=%u"
        " ra=0x%llx t4fc=%d p500=%d b4a4=%u b4a6=%u b50c=%u b50d=%u w4c8=%u"
        " vt38=0x%llx",
        side, (unsigned long long)bootMs,
        static_cast<unsigned>(threadGetCurHandle()),
        (unsigned long long)renderExport,
        (unsigned long long)(uintptr_t)jniEnvironment,
        (unsigned long long)(uintptr_t)activityObject,
        arg2, static_cast<unsigned>(arg3),
        (unsigned long long)snap.activity,
        (unsigned long long)(*(reinterpret_cast<const volatile uintptr_t*>(
            snap.activity + 0x58))),
        (unsigned long long)snap.renderer,
        index4a0, snap.width, snap.height, aspect4c0,
        cached4b0, cached4b4, mode4b8, mode4bc,
        static_cast<unsigned>(flag4d2), retry4d4, base0088,
        snap.frameState, snap.splashFrames,
        static_cast<unsigned>(snap.paused),
        static_cast<unsigned>(snap.flag4d1),
        static_cast<unsigned>(snap.containerActive),
        static_cast<unsigned>(snap.containerReady),
        static_cast<unsigned>(snap.renderer120),
        static_cast<unsigned>(snap.renderer38c),
        static_cast<unsigned>(snap.splashExit),
        static_cast<unsigned>(snap.splashFlagAb),
        static_cast<unsigned>(snap.splashFlagAc),
        (unsigned long long)renderArg, tier4fc, parsed500,
        b4a4, b4a6, b50c, b50d, w4c8,
        static_cast<unsigned long long>(slot38));
    return 0;
}

void writeGuestViewState(const char* progressPath, uintptr_t renderExport,
                         unsigned long long ordinal) {
    if (progressPath == nullptr) {
        return;
    }
    const GuestActivitySnapshot snap = readGuestActivitySnapshot(renderExport);
    const GuestViewGlStats stats = guestViewGlStats();
    char details[384]{};
    // Append-only sidecar: writeGuestBootProgress truncates, and the final
    // handoff-process-exit line wiped every guest-activity dump (round 11).
    constexpr const char* kViewLog = "sdmc:/switch/rr3-native-rehost.guest-view.log";
    if (!snap.valid) {
        appendGuestBootLine(kViewLog, "guest-activity-null", ordinal, 0);
        return;
    }
    const int written = __builtin_snprintf(
        details, sizeof(details),
        "a4=%u a5=%u a6=%u d0=%u d1=%u d8=%d dc=%d eng=%u engp=%llx w=%d h=%d "
        "ca=%u cr=%u se=%u c38c=%u cq0=%llx cq1=%llx cq2=%llx "
        "gl=%u/%u/%u/%u/%u/%u/%u vp=%u sc=%u fbo=%u/%u st=%x buf=%u texb=%u vap=%u "
        "t0=%u b0=%u lasttex=%u lastbuf=%u gentex=%u genbuf=%u lastgen=%u/%u hinj=%u lastvp=%u,%u,%u,%u",
        snap.glObjectsCreated, snap.landscapeApplied, snap.isLandscape,
        snap.paused, snap.flag4d1, snap.frameState, snap.splashFrames,
        snap.engineReady, static_cast<unsigned long long>(snap.engine),
        snap.width, snap.height,
        snap.containerActive, snap.containerReady, snap.splashExit, snap.renderer38c,
        static_cast<unsigned long long>(snap.containerQ0),
        static_cast<unsigned long long>(snap.containerQ1),
        static_cast<unsigned long long>(snap.containerQ2),
        stats.clears, stats.drawArrays,
        stats.drawElements, stats.texImage2D, stats.compressedTexImage2D,
        stats.bindFramebuffer, stats.useProgram, stats.viewports, stats.scissors,
        stats.fboChecks, stats.fboIncomplete, stats.lastFboStatus,
        stats.bindBuffer, stats.bindTexture, stats.vertexAttribPointer,
        stats.bindTextureZero, stats.bindBufferZero,
        stats.lastBoundTexture, stats.lastBoundBuffer,
        stats.genTextures, stats.genBuffers, stats.lastGenTexture,
        stats.lastGenBuffer, stats.hostTexInject,
        stats.lastViewport[0], stats.lastViewport[1], stats.lastViewport[2],
        stats.lastViewport[3]);
    if (written > 0) {
        appendGuestBootLine(kViewLog, "guest-activity", ordinal,
                            snap.activity, details);
    }
}

// ---------------------------------------------------------------------------
// Frame-loop driver: which thread calls the guest's onViewRenderJNI.
//
// The guest boots, renders exactly one frame (the bootstrap render below, on
// the main thread, which returns), and then the FIRST render call made from
// inside the frame loop never returns. Same function, same arguments,
// different call site -- so the open question is whether the block belongs to
// the MAIN THREAD or to the CALL.
//
// "render-thread=worker" in sdmc:/switch/rr3-gfx.conf answers it: the loop
// moves to a guest worker thread created through guestPthreadCreate (so the
// guest sees the right Android TLS, because pthread_bridge's thread start
// installs a GuestTlsScope, and the census attributes the thread), and the
// main thread does nothing but wait. The main thread MUST NOT also call
// render, or the two threads race the same guest state and the run proves
// nothing.
//
// Default is the byte-for-byte historical path: the main thread runs the loop
// itself. Nothing here is on that path but one branch and one conf read.
// ---------------------------------------------------------------------------

struct FrameLoopContext {
    GuestViewProbe* probe;
    void* jniEnvironment;
    void* activityObject;
    uintptr_t renderTarget;
    EGLDisplay display;
    EGLSurface surface;
    EGLContext context;
    const char* progressPath;
    PadState pad;
    uint64_t frames;
    uint32_t lastGlError;
    bool worker;
    // Set by the driver, whatever thread it runs on. Release/acquire is the
    // whole handshake: the main thread sleeps on it and then reads frames.
    std::atomic<bool> done;
};

// Defined at the end of this file, after runGuestViewProbe, because the body
// is the frame loop verbatim and it must stay textually below the bootstrap
// render it is compared against.
void* frameLoopDriver(void* opaque);

} // namespace

void configureBootWindowSurface(NWindow* window, bool logDimensions) {
    rr3::initSwitchPlatform();
    const auto bootGfxPreset = rr3::switchPlatformSettings().graphicsPreset;
    rr3::gfxSetExperimentalUltra(
        bootGfxPreset == rr3::platform::GraphicsPreset::UltraExp);
    rr3::gfxSetAnisoTrilinearEnabled(
        bootGfxPreset == rr3::platform::GraphicsPreset::SwitchUltra ||
        bootGfxPreset == rr3::platform::GraphicsPreset::UltraExp);
    int reqW = 1280;
    int reqH = 720;
    rr3::resolveSwitchStartupSurfaceSize(&reqW, &reqH);
    int actualW = reqW;
    int actualH = reqH;
    Result dimRc = 0;
    if (window != nullptr && !gfxNullActive()) {
        dimRc = nwindowSetDimensions(window, static_cast<u32>(reqW),
                                     static_cast<u32>(reqH));
        u32 nwW = 0;
        u32 nwH = 0;
        if (R_SUCCEEDED(nwindowGetDimensions(window, &nwW, &nwH)) &&
            nwW >= 640 && nwH >= 360) {
            actualW = static_cast<int>(nwW);
            actualH = static_cast<int>(nwH);
        } else if (R_FAILED(dimRc)) {
            actualW = 1280;
            actualH = 720;
        }
    }
    gfxSetRealSurfaceSize(actualW, actualH);
    if (logDimensions) {
        char diag[160];
        std::snprintf(diag, sizeof(diag),
                      "req=%dx%d actual=%dx%d docked=%d rc=0x%x",
                      reqW, reqH, actualW, actualH,
                      rr3::switchPlatformIsDocked() ? 1 : 0,
                      static_cast<unsigned>(dimRc));
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "view-nwindow-size", 252, 0, diag);
    }
}

GuestViewProbe runGuestViewProbe(NWindow* window, const char* progressPath) {
    GuestViewProbe probe{};
    probe.attempted = true;
    probe.surfaceMode = 1; // default NWindow surface
    noteBootTiming("view-enter");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-probe-enter", 240, 0);
    if (window == nullptr) {
        probe.failureCode = 5;
        probe.eglError = EGL_BAD_NATIVE_WINDOW;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-null-window", 241, 0);
        return probe;
    }

    // Resolve every callback before installing guest TLS. This keeps a missing
    // export a normal diagnostic result rather than a fault in the guest scope.
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-resolve-created", 242, 0);
    const uintptr_t createdTarget = resolveMainImageExport(kCreatedExport);
    if (createdTarget == 0) {
        probe.failureCode = 1;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-resolve-created-fail", 243, 0);
        return probe;
    }
    probe.createdResolved = true;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-resolve-changed", 244, 0);
    const uintptr_t changedTarget = resolveMainImageExport(kChangedExport);
    if (changedTarget == 0) {
        probe.failureCode = 3;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-resolve-changed-fail", 245, 0);
        return probe;
    }
    probe.changedResolved = true;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-resolve-render", 246, 0);
    const uintptr_t renderTarget = resolveMainImageExport(kRenderExport);
    if (renderTarget == 0) {
        probe.failureCode = 4;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-resolve-render-fail", 247, 0);
        return probe;
    }
    probe.renderResolved = true;
    g_renderTarget = renderTarget;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-resolve-ok", 248, 0);

    // ---- EGL autopsy: see the comment above -------------------------------
    if (gfxPerCallLog()) {
        std::FILE* f = std::fopen(kEglWatchdogPath, "wb");
        if (f != nullptr) {
            std::fprintf(f, "egl-probe begin\n");
            std::fclose(f);
        }
    }
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "view-egl-probe-begin", 249, 0);

    {
        // No-display queries touch no device: if these hang, Mesa's own
        // initialisation is the wall, not DRM or the EGL platform.
        const char* vendor = eglQueryString(EGL_NO_DISPLAY, EGL_VENDOR);
        const char* version = eglQueryString(EGL_NO_DISPLAY, EGL_VERSION);
        const char* apis = eglQueryString(EGL_NO_DISPLAY, EGL_CLIENT_APIS);
        const char* exts = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
        char diag[256];
        __builtin_snprintf(diag, sizeof(diag),
            "egl-nodisplay: vendor=%s version=%s apis=%s ext_len=%d",
            vendor != nullptr ? vendor : "(null)",
            version != nullptr ? version : "(null)",
            apis != nullptr ? apis : "(null)",
            exts != nullptr ? (int)std::strlen(exts) : -1);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            diag, 249, 1);
        if (exts != nullptr && gfxPerCallLog()) {
            // The extension list is what decides whether any Mesa platform
            // could ever open a display here, so keep it verbatim on disk.
            std::FILE* f = std::fopen(kEglWatchdogPath, "ab");
            if (f != nullptr) {
                std::fprintf(f, "egl-extensions: %s\n", exts);
                std::fclose(f);
            }
        }
    }
    {
        // eglGetProcAddress yields a function pointer type; route through
        // uintptr_t so it can be printed rather than converted to void*.
        const auto platformExt =
            reinterpret_cast<uintptr_t>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
        const auto platformCore =
            reinterpret_cast<uintptr_t>(eglGetProcAddress("eglGetPlatformDisplay"));
        char diag[128];
        __builtin_snprintf(diag, sizeof(diag),
            "egl-proc: platformDisplayEXT=0x%llx platformDisplay=0x%llx",
            (unsigned long long)platformExt, (unsigned long long)platformCore);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            diag, 249, 2);
    }
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "view-egl-probe-end", 249, 0);

    rr3::initSwitchPlatform();
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config{};
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    const bool adoptedEarlyEgl = rr3::adoptEarlyBootSplashEgl(
        window, &display, &config, &surface, &context);
    if (adoptedEarlyEgl) {
        probe.displayCreated = true;
        probe.initialized = true;
        probe.configChosen = true;
        probe.surfaceCreated = true;
        probe.contextCreated = true;
        probe.madeCurrent = true;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "view-egl-adopted-early", 257, 0);
    } else {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-get-display", 249, 0);
        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        // TRIED AND REFUTED 2026-10-11, archive 20261011-1*mesa1, tag mesa1:
        // building the display from the enumerated device instead --
        //     eglQueryDevicesEXT -> eglGetPlatformDisplayEXT(EGL_PLATFORM_DEVICE_EXT, dev)
        // -- works exactly as far as it can be observed working and changes
        // nothing afterwards:
        //     device-platform: max=1 found=1 first=0x80c41b10
        //     dev[0]=0x80c41b10 display=0x2103eb1ac0     <- valid, non-null
        //     view-egl-get-display-ret
        //     view-egl-init-begin                        <- and then nothing, 412 s
        // Identical to the default-platform path. So the display handle is NOT the
        // bug: eglInitialize blocks on ANY display in this process. That kills the
        // "wrong platform enum" hypothesis outright, and leaves the real question
        // open -- something about this process's GPU frontend state before
        // runGuestViewProbe ever asks for a display.
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-get-display-ret", 249, 0);

        if (display == EGL_NO_DISPLAY) {
            probe.failureCode = 5;
            logEglFailure("getDisplay", display, probe);
            return probe;
        }
        probe.displayCreated = true;

        EGLint major = 0;
        EGLint minor = 0;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-init-begin", 249, 0);
        if (eglInitialize(display, &major, &minor) != EGL_TRUE) {
            probe.failureCode = 5;
            logEglFailure("initialize", display, probe);
            eglTerminate(display);
            return probe;
        }
        probe.initialized = true;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-init-ok", 250, 0);

        if (!rr3::chooseSwitchEglConfig(display, &config)) {
            probe.failureCode = 5;
            recordEglFailure(probe);
            eglTerminate(display);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-config-fail", 251, 0);
            return probe;
        }
        probe.configChosen = true;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-config-ok", 252, 0);

        rr3::configureBootWindowSurface(window, true);

        surface = eglCreateWindowSurface(display, config, window, nullptr);
        if (surface == EGL_NO_SURFACE) {
            probe.failureCode = 5;
            recordEglFailure(probe);
            eglTerminate(display);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-surface-fail", 253, 0);
            return probe;
        }
        probe.surfaceCreated = true;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-surface-ok", 254, 0);

        constexpr EGLint contextAttributes[] = {
            EGL_CONTEXT_CLIENT_VERSION, 2,
            EGL_NONE,
        };
        context = eglCreateContext(
            display, config, EGL_NO_CONTEXT, contextAttributes);
        if (context == EGL_NO_CONTEXT) {
            probe.failureCode = 5;
            logEglFailure("createContext", display, probe);
            releaseEgl(display, surface, EGL_NO_CONTEXT);
            return probe;
        }
        probe.contextCreated = true;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-context-ok", 255, 0);

        if (eglMakeCurrent(display, surface, surface, context) != EGL_TRUE) {
            probe.failureCode = 5;
            recordEglFailure(probe);
            releaseEgl(display, surface, context);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-current-fail", 256, 0);
            return probe;
        }
        probe.madeCurrent = true;
        guestViewSetGlContextOwner(static_cast<uint32_t>(threadGetCurHandle()));
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-egl-current-ok", 257, 0);
        // Present the bundled ArakiW tribute splash immediately so the Switch screen
        // displays artwork instead of black while onViewCreatedJNI / onViewChangedJNI
        // compile GLSL shaders and load initial assets.
        rr3::presentBootSplashEgl(display, surface, gfxRealSurfaceWidth(),
                                  gfxRealSurfaceHeight());
    }

    // THE OFFSCREEN TARGET, BEFORE THE GUEST'S FIRST VIEW CALLBACK.
    //
    // The guest is told the view size in onViewChangedJNI and it lays out for
    // it AND sets its viewport to it, so a view bigger than the 1280x720
    // window needs a real surface of that size -- or the picture lands in a
    // corner (measured, q67).  If the config asks for one and the target can
    // be made, the guest gets it; if not, the view stays 1280x720 and the
    // clamp says so in the log.
    //
    // ====================================================================
    // IT IS OFF, AND THAT IS A MEASURED DECISION, NOT AN ABANDONMENT.
    //
    // Five runs (q76..q80, archives 20261101-051853 / -052921 / -053518 /
    // -054150 / -054722) measured the offscreen path end to end:
    //
    //   * the guest renders its scene into ITS OWN framebuffer, whose size
    //     is the view size (1280x720 at the shipped view, 2048x1152 at the
    //     HD view -- q77 and q79), and composites into the default one;
    //   * the port's own offscreen target made the screen FLAT: one colour,
    //     rgba(0,0,0,0), every frame, while the guest was provably alive
    //     and drawing (the event card's labels were laid out and drawn with
    //     ink into the target in the very same frames -- q80);
    //   * redirecting the guest's own "bind the default framebuffer" into
    //     the target (q78) did not change that: the UI was drawn into the
    //     target and the target still read back flat.
    //
    // So the port does NOT own a second framebuffer for the guest.  The view
    // stays clamped to the real surface, the guest's own framebuffer is the
    // one it renders into, and the picture is CORRECT (q79: the event card
    // measures 18/15/16 px of ink with 10 and 13 rows between the labels,
    // the same as the verified run q71).
    //
    // What is left here is the scaffolding, so the next attempt starts from
    // the measurements instead of from the guess that produced them.
    // ====================================================================
    {
        const int wantedWidth = gfxViewWidthOverride();
        const int wantedHeight = gfxViewHeightOverride();
        const int surfW = gfxRealSurfaceWidth();
        const int surfH = gfxRealSurfaceHeight();
        constexpr bool kEnableOffscreenTarget = false;
        if (!kEnableOffscreenTarget && (wantedWidth > surfW || wantedHeight > surfH)) {
            char diag[224];
            __builtin_snprintf(
                diag, sizeof(diag),
                "view %dx%d was asked for but the port owns no offscreen "
                "target: the guest renders into its own framebuffer and the "
                "port's target made the screen flat (measured, q76-q80). "
                "The view stays %dx%d and the picture stays correct.",
                wantedWidth, wantedHeight, surfW, surfH);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log", "hd-target",
                258, 0, diag);
        }
        if (kEnableOffscreenTarget &&
            (wantedWidth > 1280 || wantedHeight > 720)) {
            if (!hdTargetCreate(wantedWidth > 0 ? wantedWidth : 1280,
                                wantedHeight > 0 ? wantedHeight : 720)) {
                char diag[160];
                __builtin_snprintf(diag, sizeof(diag),
                                   "offscreen target %dx%d could not be made; "
                                   "the view stays 1280x720",
                                   wantedWidth, wantedHeight);
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log", "hd-target",
                    258, 0, diag);
            }
        }
    }

    // First exercise the exact host GLES call that the guest's first View
    // initialization uses. This is deliberately outside GuestTlsScope so a
    // bad NWindow/EGL handoff is separated from a Mesa/TLS interaction.
    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "view-host-gl-outside-enter", 0, 0);
    }
    probe.hostGlOutsideTlsCalled = true;
    const GLubyte* outsideVersion = ::glGetString(GL_VERSION);
    probe.hostGlOutsideTlsReturned = true;
    probe.hostGlOutsideTlsNonNull = outsideVersion != nullptr;
    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "view-host-gl-outside-return",
                               outsideVersion != nullptr ? 1 : 0, 0);
    }

    // The callbacks use the Activity object and JNI table created by the
    // preceding guest-entry probe. EGL is deliberately established first so
    // every guest GL dereference sees the same live context and NWindow.
    const JniSlotHistogram beforeCreated = captureJniHistogram();
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-tls-scope-enter", 258, 0);
    GuestTlsScope tlsScope;
    if (!tlsScope.active()) {
        probe.failureCode = 2;
        releaseEgl(display, surface, context);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-tls-scope-fail", 259, 0);
        return probe;
    }
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-tls-scope-ok", 260, 0);

    // Repeat the host query while TPIDR_EL0 has the Android-compatible layout.
    // If this is the last breadcrumb, Mesa/its driver path閳ユ攺ot guest code閳ユ攰s
    // the first component that depends on the guest TLS register.
    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "view-host-gl-inside-enter", 0, 0);
    }
    probe.hostGlInsideTlsCalled = true;
    const GLubyte* insideVersion = ::glGetString(GL_VERSION);
    probe.hostGlInsideTlsReturned = true;
    probe.hostGlInsideTlsNonNull = insideVersion != nullptr;
    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "view-host-gl-inside-return",
                               insideVersion != nullptr ? 1 : 0, 0);
    }

    // Bind the trace only around guest callbacks. The resolver target remains
    // transparent everywhere else, including the independent renderer NRO.
    enableGuestViewGlTrace(progressPath);
    // LIFECYCLE ORDER. onCreateJNI must run BEFORE onViewCreatedJNI.
    //
    // The guest's exported onViewCreatedJNI (0x12b35e4) is four instructions:
    //
    //   0x12b35e4  adrp x8, #0x1f6e000
    //   0x12b35e8  ldr  x8, [x8, #0x540]      ; the MainActivity singleton cell
    //   0x12b35ec  ldr  x0, [x8]
    //   0x12b35f0  cbz  x0, #0x12b35f8        ; NULL -> silent return
    //   0x12b35f4  b    #0x12ad504            ; otherwise build the term-1 object
    //
    // and func 0x12ad504 is a ONE-SHOT: `ldrb w8,[x19,#0x4a4] ; cbz` builds the
    // object on first entry, and every later entry dereferences it with no null
    // check. That object's vtable[21] is 0x14851e8 -- the menu loader the
    // per-frame gate at 0x12af010 calls:
    //
    //   0x12aefb8  ldr  x23, [x23, #0xf50]   ; GOT 0x1f6df50, the term-1 cell
    //   0x12aefc4  cbz  x8, #0x12af014        ; TERM 1 of the four-way AND
    //   ... cc->[0x4c1], the vtable[17] tag ...
    //   0x12af010  blr  x8                   ; vtable[21] = menu loader
    //
    // The host called onViewCreatedJNI from runGuestViewProbe (main.cpp:1176)
    // while onCreateJNI only runs later, from runGuestEntryProbe (main.cpp:
    // 1276). So the singleton was null at that moment, the cbz fired, and term
    // 1 stayed false for the whole run -- 136/136 polls reading 0x0. Everything
    // downstream of the gate was never entered.
    //
    // This is a host ordering bug, not a guest limitation, and it is not an
    // anti-cheat gate: no credential is involved, only a null check on an
    // object this same process is responsible for creating first.
    cloudcell_pump("before-created");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-call-created", 261, 0);
    if (progressPath != nullptr) {
        writeGuestBootProgress(
            progressPath, "onViewCreatedJNI", 0,
            static_cast<unsigned long long>(createdTarget));
    }
    void* jniEnvironment = guestJniEnvironment();
    void* activityObject = guestActivityObject();
    // LIFECYCLE ORDER. onCreateJNI must run BEFORE onViewCreatedJNI.
    //
    // The guest's exported onViewCreatedJNI (0x12b35e4) is four instructions:
    //
    //   0x12b35e4  adrp x8, #0x1f6e000
    //   0x12b35e8  ldr  x8, [x8, #0x540]      ; the MainActivity singleton cell
    //   0x12b35ec  ldr  x0, [x8]
    //   0x12b35f0  cbz  x0, #0x12b35f8        ; NULL -> silent return
    //   0x12b35f4  b    #0x12ad504            ; otherwise build the term-1 object
    //
    // and func 0x12ad504 is a ONE-SHOT: `ldrb w8,[x19,#0x4a4] ; cbz` builds the
    // object on first entry, and every later entry dereferences it with no null
    // check. That object's vtable[21] is 0x14851e8 -- the menu loader the
    // per-frame gate at 0x12af010 calls:
    //
    //   0x12aefb8  ldr  x23, [x23, #0xf50]   ; GOT 0x1f6df50, the term-1 cell
    //   0x12aefc4  cbz  x8, #0x12af014        ; TERM 1 of the four-way AND
    //   ... cc->[0x4c1], the vtable[17] tag ...
    //   0x12af010  blr  x8                   ; vtable[21] = menu loader
    //
    // The host called onViewCreatedJNI from runGuestViewProbe (main.cpp:1176)
    // while onCreateJNI only ran later, from runGuestEntryProbe (main.cpp:
    // 1276). So the singleton was null at that moment, the cbz fired, and term
    // 1 stayed false for the whole run -- 136/136 polls reading 0x0. Everything
    // downstream of the gate was never entered.
    //
    // This is a host ordering bug, not a guest limitation, and it is not an
    // anti-cheat gate: no credential is involved, only a null check on an
    // object this same process is responsible for creating first.
    //
    // Both call sites are direct branches, confirmed by scanning every bl/b in
    // .text: 0x12ad504 is reached only from 0x12b35f4, and the per-frame
    // function 0x12aea7c only from 0x12b3624. An earlier reverse pass reported
    // both as having zero direct callers; that was a scanner defect (capstone
    // yields the already-scaled displacement, so comparing it against an
    // unscaled imm12 silently matches nothing).
    const uintptr_t createTarget =
        resolveMainImageExport(
            "Java_com_firemint_realracing_MainActivity_onCreateJNI");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "onCreateJNI-pre", 110,
                        static_cast<unsigned long long>(createTarget));
    if (createTarget != 0) {
        // Twice, deliberately. onCreateJNI is a get-or-create:
        //
        //   0x12b3150  cbz  x8, #0x12b3160     ; NULL -> allocate + construct
        //   0x12b3154  ...                       ; NON-NULL -> return, skip
        //   0x12b3160  mov  w0, #0x540
        //   0x12b3178  b    #0x12ac2dc           ; tail-call MainActivity ctor
        //
        // so a second call is a cheap no-op when the cell is already set, and
        // a retry when it is not. Static analysis of the constructor
        // (0x12ac2dc) found exactly four stores to the cell at 0x1f97030 and
        // only one of them produces: 0x12ac330, which sits AFTER
        // `bl #0x12b62c8` at 0x12ac310 -- a call that dereferences x1 through a
        // JNIEnv vtable. A first call that does not reach that store leaves the
        // cell null, and onViewCreatedJNI then takes its silent
        // `cbz #0x12b35f8` and the term-1 object is never built.
        //
        // The archived logs show the guest itself calling onCreateJNI a second
        // time (CREATE at log line 195, right after view-call-created at 193),
        // and later logging "onWindowFocusChanged: hasFocus true", which is only
        // reachable past the same cell's null check at 0x12b3514. So the cell
        // does get populated -- just not in time for the first onViewCreatedJNI.
        //
        // Calling it twice here closes that window without changing guest
        // semantics: it is the same export, the same arguments, and the same
        // idempotent contract.
        for (int attempt = 0; attempt < 2; ++attempt) {
            reinterpret_cast<void (*)(void*, void*)>(createTarget)(
                jniEnvironment, activityObject);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                attempt == 0 ? "onCreateJNI-ret-a"
                                             : "onCreateJNI-ret-b",
                                110, 0);
        }
    }
    probe.createdCalled = true;
    noteBootTiming("view-created-enter");
    reinterpret_cast<void (*)(void*, void*)>(createdTarget)(
        jniEnvironment, activityObject);
    noteBootTiming("view-created-return");
    probe.createdReturned = true;
    cloudcell_pump("after-created");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-created-ret", 262, 0);
    const JniSlotHistogram afterCreated = captureJniHistogram();
    probe.createdJni = diffJniHistograms(afterCreated, beforeCreated);

    cloudcell_pump("before-changed");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-call-changed", 263, 0);
    if (progressPath != nullptr) {
        writeGuestBootProgress(
            progressPath, "onViewChangedJNI", 0,
            static_cast<unsigned long long>(changedTarget));
    }
    probe.changedCalled = true;
    // THE SIZE THE GUEST BELIEVES ITS VIEW IS.  This is the guest's screen:
    // it is what the guest prints as "Res base: %dx%d", and it is what its
    // GUI atlas filter compares against (ELF 0x10f8ec8: a folder survives
    // only when width <= screenW || height <= screenH).  At 1280x720 the
    // 2048x1536 tree on the HD volume fails both tests and is dropped, so
    // the 2D UI is a 960x640 atlas scaled up.
    //
    // rr3-screen.txt's "view=WxH" changes it; absent that key this is the
    // 1280x720 the port has always said.
    const int viewWidth = gfxViewWidth();
    const int viewHeight = gfxViewHeight();
    {
        // Where the view actually lands on the screen.  A letterboxed view
        // and a stretched one look identical in this log and completely
        // different on the screen, so the rectangle is part of the record.
        const GfxPresentRect present =
            gfxPresentRect(gfxRealSurfaceWidth(), gfxRealSurfaceHeight());
        char detail[160];
        std::snprintf(detail, sizeof(detail),
                      "view=%dx%d present=%d,%d %dx%d", viewWidth, viewHeight,
                      present.x, present.y, present.width, present.height);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "view-size", 0, 0, detail);
    }
    noteBootTiming("view-changed-enter");
    reinterpret_cast<void (*)(void*, void*, int, int, int, int)>(changedTarget)(
        jniEnvironment, activityObject, viewWidth, viewHeight, 0, 0);
    noteBootTiming("view-changed-return");
    // Keep Horizon OS in ApmCpuBoostMode_Normal (full GPU clock, stock-safe
    // CPU/RAM clocks) throughout initialization, menus, and tutorial/track races.
    probe.changedReturned = true;
    cloudcell_pump("after-changed");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-changed-ret", 264, 0);
    // Sample the guest's path-resolver gate HERE, before the render call, and
    // not only in the frame loop. The failures being chased
    // ("LoadReadOnlyMappedFile failed getting full path") happen during this
    // window; a sample taken later measures a state the guest has already left.
    // The frame-loop sample read the first byte as 1, which would have said the
    // gate is satisfied -- and that reading is worthless if the byte was 0
    // during the failures.
    noteContentRootGate("after-changed", renderTarget);
    const JniSlotHistogram afterChanged = captureJniHistogram();
    probe.changedJni = diffJniHistograms(afterChanged, afterCreated);

    // First-landscape Changed is supposed to run FUN_013b4328 which sets
    // engine+0xa (render early-outs / empty update while it is 0). If the
    // guest skipped that path, force the flag so the frame loop can draw.
    // Also force the three gates the resource FSM needs to leave splash:
    // container+0xa (menu draw), container+0x20 (ready), renderer+0x1f5a9
    // (splash閳姦enu). Guest never sets 0x1f5a9; without it the menu layout
    // switch never runs and no sprite atlases are opened.
    {
        const GuestActivitySnapshot afterChangedSnap =
            readGuestActivitySnapshot(renderTarget);
        if (afterChangedSnap.valid) {
            const uintptr_t engine =
                *reinterpret_cast<const uintptr_t*>(afterChangedSnap.activity + 0x58);
            if (engine != 0) {
                volatile uint8_t* ready =
                    reinterpret_cast<volatile uint8_t*>(engine + 0xa);
                if (*ready == 0) {
                    *ready = 1;
                    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                        "force-engine-ready", 78, engine);
                }
            }
            if (afterChangedSnap.container != 0) {
                volatile uint8_t* active =
                    reinterpret_cast<volatile uint8_t*>(afterChangedSnap.container + 0xa);
                if (*active == 0) {
                    *active = 1;
                    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                        "force-container-active", 80,
                                        afterChangedSnap.container);
                }
                volatile uint8_t* containerReady =
                    reinterpret_cast<volatile uint8_t*>(afterChangedSnap.container + 0x20);
                if (*containerReady == 0) {
                    *containerReady = 1;
                    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                        "force-container-ready", 81,
                                        afterChangedSnap.container);
                }
            }
            // Do NOT force frameState 閿?let the guest run its natural
            // warmup(1/2/3)閳墱L-reset(4)閳姱plash(5)閳姦enu sequence. The
            // connect() stub already prevents HTTP blocking.
            // Force renderer splash閳姦enu gate bytes. The main-render path
            // at 0x12aed14 reads renderer+0x1f5a9; if 0 it skips menu layout.
            // When non-zero it also checks +0x1f5ab, +0x1f5ac, +0x120.
            // renderer = *container (containerQ0). Only write when the
            // pointer is clearly on the heap (>4 GiB) 閿?writing
            // container+0x1f5a9 is OOB and crashed (round 32).
            //
            // A/B SWITCH, added 2026-10-04. DEFAULT IS OFF (leave the guest's
            // own state machine alone).
            //
            // Reason: the same call, with the same arguments, RETURNS on the
            // first JNI view render (view-call-render 265 / view-render-ret
            // 266) and does NOT return on the second, from the frame loop
            // (render-call-pre 285, no post). So the failure is state that
            // changed after the first frame -- and these four writes are the
            // only thing this tree does to the renderer between those two
            // calls. Forcing a guest's "splash has exited" bits by hand skips
            // whatever it does on the real transition, and 0x12aed14 is inside
            // the very function being wedged.
            //
            // AND NOW THE REAL REASON, read off the bytes (render-head.py,
            // 0x12aed14..0x12aede0):
            //
            //   0x12aed28  ldrb w10, [x9]        ; x9 = renderer + 0x1f5a9
            //   0x12aed2c  cbz  w10, 0x12aed7c   ; 0 -> take the other arm
            //   ...                                  (does 0x12ab4d8/0x12b4588)
            //   0x12aeddc  strb wzr, [x8, x9]    ; renderer[0x1f5a9] = 0
            //
            // The guest CLEARS that byte itself as soon as it has consumed it.
            // It is a one-shot "splash has exited, do the transition" flag, not
            // a level. The per-frame re-assert further down this file (which is
            // not guarded by this switch) put it back to 1 every 16 ms, so the
            // guest re-entered the menu transition 60 times a second forever.
            // That is the wedge, and it is ours.
#ifndef RR3_FORCE_SPLASH_FLAGS
#define RR3_FORCE_SPLASH_FLAGS 0
#endif
            if (RR3_FORCE_SPLASH_FLAGS &&
                afterChangedSnap.renderer != 0 &&
                afterChangedSnap.renderer > 0x100000000ULL) {
                volatile uint8_t* r = reinterpret_cast<volatile uint8_t*>(
                    afterChangedSnap.renderer);
                const uint8_t before = r[0x1f5a9];
                if (before == 0) {
                    r[0x1f5a9] = 1;
                    appendGuestBootLine(
                        "sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "force-splash-exit", 91,
                        static_cast<unsigned long long>(r[0x1f5a9]));
                }
                if (r[0x1f5ab] == 0) {
                    r[0x1f5ab] = 1;
                }
                if (r[0x1f5ac] == 0) {
                    r[0x1f5ac] = 1;
                }
                if (r[0x120] == 0) {
                    r[0x120] = 1;
                }
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    "force-splash-flags", 92,
                    (static_cast<unsigned long long>(r[0x1f5a9]) << 24) |
                    (static_cast<unsigned long long>(r[0x1f5ab]) << 16) |
                    (static_cast<unsigned long long>(r[0x1f5ac]) << 8) |
                    static_cast<unsigned long long>(r[0x120]));
            }
        }
    }

    cloudcell_pump("before-render");
    // Thread identity added 2026-10-04. The 265/266/285 numbers on these
    // breadcrumbs are SEQUENTIAL LOG ORDINALS, not thread handles -- the
    // frame-loop straddle is the only line that carried a real handle
    // (th=0x...), so the thread the first, returning render ran on could not be
    // compared with the thread the wedging one runs on. That comparison is the
    // whole test for SaveManager.cpp:699's "You can not load a save game on a
    // non main thread" (xref 0x13a4468), so both call sites now record it.
    {
        char tdiag[96];
        __builtin_snprintf(
            tdiag, sizeof(tdiag), "th=0x%llx site=jni-view-render",
            static_cast<unsigned long long>(threadGetCurHandle()));
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "view-call-render", 265,
                            static_cast<unsigned long long>(threadGetCurHandle()),
                            tdiag);
    }
    if (progressPath != nullptr) {
        writeGuestBootProgress(
            progressPath, "onViewRenderJNI", 0,
            static_cast<unsigned long long>(renderTarget));
    }
    probe.renderCalled = true;
    // The guest render entry receives a render mode and flags, not dimensions;
    // mode 2 with no flags selects the normal foreground surface path.
    reinterpret_cast<void (*)(void*, void*, int, uint32_t)>(renderTarget)(
        jniEnvironment, activityObject, 2, 0);
    probe.renderReturned = true;
    cloudcell_pump("after-render");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-render-ret", 266, 0);

    // ---- onWindowFocusChangedJNI: the one lifecycle native never delivered ---
    //
    // Decompiled (Ghidra 0x13B34F8 = elfva 0x12B34F8, size 0xD4):
    //   if (*PTR_DAT_0206e540 == 0) return;                 // activity singleton
    //   log("onWindowFocusChanged: hasFocus %s\n");
    //   if (*PTR_DAT_0206d5d8 == 0) activity[0x4d1] = hasFocus;   // <== SETS 0x4d1
    //   ... otherwise pause/resume music via FUN_015054bc/dc ...
    //   if (activity[0x4d0] && !activity[0x4d2]) return;
    //   FUN_013ad2e0(activity);                            // startMusic
    //
    // activity+0x4d1 is the hasFocus byte, and nothing else in the image writes
    // it. Calling this is still correct and still necessary -- the guest's
    // render body reads it -- but the rationale that used to sit here was
    // wrong, and it is worth recording why so nobody restores it.
    //
    // The old claim: "with +0x4d1 stuck at 0 the guest permanently takes the
    // no-surface-change arm and the frame FSM at activity+0x4d8 never advances."
    // The render entry, disassembled from raw words (0x12aea7c):
    //
    //   012aeaac  ldr  w1, [x0, #0x4a8]      ; w
    //   012aeab0  ldr  w8, [x0, #0x4b0]      ; w2
    //   012aeac0  cmp  w1, w8
    //   012aeac4  b.ne #0x12aead8            ; w != w2  -> change arm
    //   012aeac8  ldr  w8, [x19, #0x4ac]     ; h
    //   012aeacc  ldr  w9, [x19, #0x4b4]     ; h2
    //   012aead0  cmp  w8, w9
    //   012aead4  b.eq #0x12aeb20            ; h == h2  -> no-change arm
    //   012aead8  ldrb w8, [x19, #0x4d1]     ; hasFocus
    //   012aeadc  cbz  w8, #0x12aeb20        ; no focus -> no-change arm
    //   012aeaE0  ldr  w8, [x19, #0x4d4]     ; frameCounter
    //   012aeaE4  add  w9, w8, #1
    //   012aeaE8  cmp  w8, #3
    //   012aeaEC  str  w9, [x19, #0x4d4]     ; ++
    //   ...
    //   012aeb20  add  x20, x19, #0x4d4      <== BOTH arms land here
    //   012aeb28  ldr  w8, [x19, #0x4d8]     ; frameState, handled either way
    //
    // Both arms converge at 0x12aeb20, so the gate does not block the render
    // body: 0x4d8 is read and written on the no-change path too. +0x4d4 is a
    // resize debounce counter, not a per-frame tick. Two more facts kill the
    // old reading outright:
    //   * the condition is OR, not AND -- the old comment said "BOTH pairs
    //     differ", but `b.ne` on w and `b.eq` on h make it (w != w2) || (h != h2)
    //   * the surface-changed handler writes BOTH pairs. At 0x12ae72c/0x12ae730:
    //       str w21, [x20, #0x4b0]   ; w2  = new width
    //       str w19, [x20, #0x4b4]   ; h2  = new height
    //     so after any onViewChangedJNI the two pairs are equal by construction
    //     and the change arm is a debounce for resizes, exactly as a real
    //     device would behave.
    //
    // The call stays. It is part of the View lifecycle, the guest reads +0x4d1,
    // and the log line below proves the byte moved. What it is NOT is the
    // reason the guest stops at the splash -- that is still unexplained.
    {
        const uintptr_t focusTarget = resolveMainImageExport(kFocusExport);
        if (focusTarget != 0) {
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "view-call-focus", 267, 0);
            reinterpret_cast<void (*)(void*, void*, char)>(focusTarget)(
                jniEnvironment, activityObject, 1);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "view-focus-ret", 267, 0);
            const GuestActivitySnapshot focusSnap =
                readGuestActivitySnapshot(renderTarget);
            if (focusSnap.valid) {
                char diag[208];
                __builtin_snprintf(diag, sizeof(diag),
                    "focus-applied: activity=%llx flag4d1=%u paused=%u frameState=%d splash=%d"
                    " a4=%u a5=%u a6=%u surf=%dx%d",
                    static_cast<unsigned long long>(focusSnap.activity),
                    focusSnap.flag4d1, focusSnap.paused,
                    focusSnap.frameState, focusSnap.splashFrames,
                    focusSnap.glObjectsCreated, focusSnap.landscapeApplied,
                    focusSnap.isLandscape, focusSnap.width, focusSnap.height);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    diag, 267, 1);
            } else {
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "focus-applied-null-activity", 267, 1);
            }
        } else {
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "view-resolve-focus-fail", 267, 0);
        }
    }
    writeGuestBootProgress(progressPath, "onViewRenderJNI-return", 46, renderTarget);
    const JniSlotHistogram afterRender = captureJniHistogram();
    probe.renderJni = diffJniHistograms(afterRender, afterChanged);
    probe.lastTraceStage = guestViewTraceLastStage();
    probe.postGlMalloc2800Called = guestViewTraceReached(9);
    probe.postGlMalloc2800Returned = guestViewTraceReached(10);
    probe.postGlMalloc3e38Called = guestViewTraceReached(11);
    probe.postGlMalloc3e38Returned = guestViewTraceReached(12);
    probe.postGlMalloc240FirstCalled = guestViewTraceReached(23);
    probe.postGlMalloc240FirstReturned = guestViewTraceReached(24);
    probe.postGlMalloc130Called = guestViewTraceReached(25);
    probe.postGlMalloc130Returned = guestViewTraceReached(26);
    probe.postGlMalloc40FirstCalled = guestViewTraceReached(27);
    probe.postGlMalloc40FirstReturned = guestViewTraceReached(28);
    probe.postGlMalloc40SecondCalled = guestViewTraceReached(29);
    probe.postGlMalloc40SecondReturned = guestViewTraceReached(30);

    // HOW MANY GL CALLS CAME FROM A THREAD WITH NO EGL CONTEXT.
    //
    // Written HERE, before the trace is disabled and before the first
    // swap, because that is the last moment the port is certain to still be
    // able to write.  The line is written EVEN WHEN THE COUNT IS ZERO, so
    // that "the guest made no context-less call" and "the observer never
    // ran" cannot be mistaken for each other.
    //
    // WHY IT MATTERS ON HARDWARE.  The port makes the EGL context current on
    // the main thread only.  A guest worker thread therefore has no context,
    // and on the real NVN driver a context-less GL call can wedge the
    // channel and freeze the whole console.  The emulator's software Mesa
    // turns the same call into a no-op, so the emulator cannot show this at
    // all -- which is why the number has to be carried to the device.
    {
        const uint32_t noContext = guestViewGlNoContextCount();
        const uint32_t recorded = guestViewGlNoContextRecorded();
        char details[192];
        std::snprintf(details, sizeof(details),
                      "calls=%u recorded=%u "
                      "note=the_port_makes_the_context_current_on_the_main_thread_only",
                      noContext, recorded);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gl-no-context-summary", noContext, recorded, details);
    }
    disableGuestViewGlTrace();

    writeGuestBootProgress(progressPath, "view-gl-finish-enter", 47, 0);
    glFinish();
    writeGuestBootProgress(progressPath, "view-gl-finish-return", 48, 0);
    probe.glError = static_cast<uint32_t>(glGetError());
    writeGuestBootProgress(progressPath, "view-swap-enter", 49, probe.glError);
    probe.swapped = eglSwapBuffers(display, surface) == EGL_TRUE;
    writeGuestBootProgress(progressPath, "view-swap-return", 50, probe.swapped);
    if (!probe.swapped) {
        recordEglFailure(probe);
        writeGuestBootProgress(progressPath, "view-egl-release-enter", 51, 0);
        releaseEgl(display, surface, context);
        if (progressPath != nullptr) {
            writeGuestBootProgress(
                progressPath, "guest-view-swap-failed", 3,
                static_cast<unsigned long long>(renderTarget));
        }
        return probe;
    }

    noteBootTiming("initial-swap-return");
    // P3 persistent frame loop: keep the EGL context/surface alive and drive
    // the guest Render callback each frame instead of releasing after one swap.
    // The guest worker threads created during Changed keep using this context,
    // so it must stay current until the operator exits the game state.
    probe.frameLoopEntered = true;
    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "frame-loop-enter", 70, 0);
    }

    // Host clear once so a guest that draws nothing shows solid blue instead
    // of Mesa's undefined checkerboard. If the screen stays checkerboard the
    // guest itself is presenting garbage.
    glClearColor(0.05f, 0.12f, 0.35f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    setGuestInputProgressPath(progressPath);
    prepareGuestControllerInput();
    connectGuestController(jniEnvironment, activityObject, 1);

    // Create fake cloudcell + menu-loader objects BEFORE the first render
    // call. The guest loads these pointers at function entry; if they are
    // NULL on frame 0, the guest crashes dereferencing them.
    {
        // Cloudcell: GOT at ELF 0x1f6d5d0; delta from onViewRenderJNI = +0xCB9FBC.
        constexpr uint64_t kCloudcellGotDelta = 0x00CB9FBCULL;
        const uintptr_t ccGot = renderTarget + kCloudcellGotDelta;
        const uintptr_t ccGlobal = *reinterpret_cast<const uintptr_t*>(ccGot);
        // Diagnostic: dump GOT entry value.
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            "cc-got-diag", 110,
            (static_cast<unsigned long long>(ccGot & 0xFFFFFFFFULL) << 32) |
            (ccGlobal & 0xFFFFFFFFULL));
        if (ccGlobal != 0 && ccGlobal > 0x100000000ULL) {
            uintptr_t cloudcell = *reinterpret_cast<const uintptr_t*>(ccGlobal);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "cc-ptr-diag", 111,
                (static_cast<unsigned long long>(ccGlobal & 0xFFFFFFFFULL) << 32) |
                (cloudcell & 0xFFFFFFFFULL));
            if (gfxCloudcellSynthetic() &&
                (cloudcell == 0 || cloudcell < 0x100000000ULL)) {
                static uint64_t s_ccBuf[256] = {};
                static uint64_t s_ccVtable[64] = {};
                // The guest's Cloudcell init function (libRealRacing3.so
                // ~0xcd0c34, the one that logs "Cloudcell initializing with
                // environment: %s") reaches this object through vtable slots
                // 18 (+0x90) and 44 (+0x160) -- and the x29 frame walk that
                // named it also showed the receiver is our synthetic object.
                // Until now every unpinned slot silently shared the i%2
                // alternation, so we could not see which slot the guest
                // actually calls, or how often, or from where.
                // Every unpinned slot now routes through a per-slot trampoline
                // that logs (slot, caller) under a global budget and then
                // returns exactly what the old parity default returned, so
                // this is observation-only.
                for (int i = 0; i < 64; ++i) {
                    s_ccVtable[i] = kCloudcellSlotTable[i];
                }
                struct VtablePin {
                    int index;
                    uint64_t target;
                    const char* why;
                };
                // The i%2 alternation got every recorded call site backwards.
                //   +48  (i=6)  void, must preserve x0      -> void stub (returns self)
                //   +136 (i=17) returns bool, 0 == "proceed" -> bool stub (returns 0)
                //   +272 (i=34) CloudcellResume, void       -> void stub (returns self)
                //
                //   +144 (i=18) FACTORY: returns a receiver, and the caller
                //     immediately uses the return value as a pointer:
                //       ldr  x0, [x28]            ; our Cloudcell
                //       ldr  x8, [x8, #0x90]      ; this slot
                //       blr  x8
                //       mov  x24, x0              ; x24 = OUR RETURN VALUE
                //       ...
                //       ldr  x8, [x24]            ; reads x24's vtable
                //       mov  x0, x24              ; passes x24 as `this`
                //       ldr  x8, [x8, #0x160]     ; slot 44 on that object
                //     The parity default returned 0 for even slots, so x24 was
                //     null and `ldr x8, [x24]` faulted at address 0 -- that is
                //     where the main thread stopped, for ~110 s, inside
                //     onViewRenderJNI. Returning `self` is self-consistent:
                //     s_ccBuf[0] is s_ccVtable, so [self] IS a vtable.
                static const VtablePin kPins[] = {
                    {6,  reinterpret_cast<uint64_t>(&cloudcellPinRecv6),
                     "void, preserve x0"},
                    {17, reinterpret_cast<uint64_t>(&cloudcellPinZero17),
                     "returns bool, 0 = proceed"},
                    {18, reinterpret_cast<uint64_t>(&cloudcellPinRecv18),
                     "factory: returns a receiver, caller derefs it at 0xcd1744"},
                    {8,  reinterpret_cast<uint64_t>(&cloudcellPinRecv8),
                     "factory: returns a receiver, caller derefs it at 0xcd1ae8"},
                    {34, reinterpret_cast<uint64_t>(&cloudcellPinRecv34),
                     "CloudcellResume (void)"},
                    // ---- SCALAR SLOTS: the return value is read as an int, not
                    // as a receiver. Returning `self` here hands the guest an
                    // object address where it reads a small number.
                    // NOTE 0x170/8 is slot 46, NOT 47 -- 0x170 == 368 == 46*8.
                    // It is `double now_ms()`, not a scalar: both callers read it
                    // out of d0 with no fmov. See cloudcellPinTime46 above.
                    {46, reinterpret_cast<uint64_t>(&cloudcellPinTime46),
                     "CLOCK: double now_ms() read from d0; FUN_014c2098 uses it as a "
                     "600 ms throttle against *(int*)(param_1+0x58). Returning an "
                     "integer here leaves the caller reading a stale d0."},
                    {59, reinterpret_cast<uint64_t>(&cloudcellPinZero59),
                     "SCALAR: FUN_014c1f70 does *(vtable+0x1d8)() then "
                     "FUN_01cbdd28 packs the result into a blob as a 4-byte COUNT, "
                     "which FUN_014c20f4 then loops over. Returning `self` makes "
                     "it loop ~2.1e9 times."},
                    // Slot 27 is the authenticated? bit. Returning `self` here
                    // made FUN_01e0307c skip its clean "not available" exit and
                    // enter an ExclusiveMonitor/Yield/nanosleep wait loop that
                    // never ends. See cloudcellPinZero27 above.
                    {27, reinterpret_cast<uint64_t>(&cloudcellPinZero27),
                     "AUTH FLAG: FUN_01e0307c does (*(vtable+0xd8)() & 1); "
                     "0 -> log 'Unable to send Sync' and give up. Non-zero -> "
                     "wait loop that never ends."},
                };
                for (const VtablePin& pin : kPins) {
                    s_ccVtable[pin.index] = pin.target;
                }
                // Slot 3 is a GETTER: 0xab2c30 calls it and then 0xcf1018 does
                // `ldr x9,[x1] ; ldr x9,[x9,#0x10]`, i.e. it treats the result
                // as an object with a vtable. The default stub returns `self`,
                // so the guest would dereference the Cloudcell object's own
                // first word. This returns a real endpoint object instead, and
                // its slot 2 captures the continuation the caller hands over.
                s_ccVtable[3] = reinterpret_cast<uint64_t>(&cloudcellSlot3Endpoint);
                // Whatever is STILL zero after the pins is an entry the guest
                // must not be able to `blr` to zero. See the note on
                // RR3_CC_UNPINNED above for the measurement that forced this.
                static const uint64_t kCloudcellSlotFallback[64] = {
#define RR3_CSF(n) reinterpret_cast<uint64_t>(&cloudcellUnpinned##n)
                    RR3_CSF(0),  RR3_CSF(1),  RR3_CSF(2),  RR3_CSF(3),
                    RR3_CSF(4),  RR3_CSF(5),  RR3_CSF(6),  RR3_CSF(7),
                    RR3_CSF(8),  RR3_CSF(9),  RR3_CSF(10), RR3_CSF(11),
                    RR3_CSF(12), RR3_CSF(13), RR3_CSF(14), RR3_CSF(15),
                    RR3_CSF(16), RR3_CSF(17), RR3_CSF(18), RR3_CSF(19),
                    RR3_CSF(20), RR3_CSF(21), RR3_CSF(22), RR3_CSF(23),
                    RR3_CSF(24), RR3_CSF(25), RR3_CSF(26), RR3_CSF(27),
                    RR3_CSF(28), RR3_CSF(29), RR3_CSF(30), RR3_CSF(31),
                    RR3_CSF(32), RR3_CSF(33), RR3_CSF(34), RR3_CSF(35),
                    RR3_CSF(36), RR3_CSF(37), RR3_CSF(38), RR3_CSF(39),
                    RR3_CSF(40), RR3_CSF(41), RR3_CSF(42), RR3_CSF(43),
                    RR3_CSF(44), RR3_CSF(45), RR3_CSF(46), RR3_CSF(47),
                    RR3_CSF(48), RR3_CSF(49), RR3_CSF(50), RR3_CSF(51),
                    RR3_CSF(52), RR3_CSF(53), RR3_CSF(54), RR3_CSF(55),
                    RR3_CSF(56), RR3_CSF(57), RR3_CSF(58), RR3_CSF(59),
                    RR3_CSF(60), RR3_CSF(61), RR3_CSF(62), RR3_CSF(63),
#undef RR3_CSF
                };
                for (int i = 0; i < 64; ++i) {
                    if (s_ccVtable[i] == 0) {
                        s_ccVtable[i] = kCloudcellSlotFallback[i];
                    }
                }
                // Second-level object for the member at byte offset 0x10
                // (s_ccBuf[2]). See the block comment above
                // kCloudcell2SlotTable for the measured call sites.
                static uint64_t s_cc2Buf[16] = {};   // 128 bytes; only [0] is written
                static uint64_t s_cc2Vtable[32] = {};
                for (int i = 0; i < 32; ++i) {
                    s_cc2Vtable[i] = kCloudcell2SlotTable[i];
                }
                // Slots 11, 15 and 16 all feed std::string's const char*
                // ctor, so they return a real NUL-terminated string instead
                // of `self` -- an object address is not a string and strlen
                // would walk arbitrary memory. Content is not yet known, so
                // it is ""; slot 8 stays on the `self` default because the
                // caller dereferences that return as a receiver.
                static const VtablePin kPins2[] = {
                    {11, reinterpret_cast<uint64_t>(&cloudcellVtableStubString),
                     "returns const char* -> basic_string ctor at 0xcd1da0"},
                    {15, reinterpret_cast<uint64_t>(&cloudcellVtableStubString),
                     "returns const char* -> basic_string ctor at 0xcd1dbc"},
                    {16, reinterpret_cast<uint64_t>(&cloudcellVtableStubString),
                     "returns const char* -> basic_string ctor at 0xcd1e48"},
                };
                for (const VtablePin& pin : kPins2) {
                    s_cc2Vtable[pin.index] = pin.target;
                }
                s_cc2Buf[0] = reinterpret_cast<uint64_t>(s_cc2Vtable);
                s_ccBuf[2] = reinterpret_cast<uint64_t>(s_cc2Buf);
                s_ccBuf[0] = reinterpret_cast<uint64_t>(s_ccVtable);
                // Byte 1217 == 0x4c1 is the guest's "Cloudcell is available"
                // flag on this object. FUN_00bb2c30 gates every async request on
                // it:
                //
                //   if (*PTR_...ebc0 == 0 && our_object && our_object->flag_0x4c1
                //       && (pending & 1) == 0) { ... issue request; pending = 1; }
                //
                // We used to set it to 1, which told the guest Cloudcell was
                // live. It then issued a request through our stub, we never call
                // its callback, `pending` stays 1 for the rest of the run, and
                // every later request is skipped by the same guard -- the guest
                // waits forever. Setting it to 0 is the truthful answer: this
                // host has no Cloudcell backend, so the engine takes its offline
                // branch instead of queueing a request nobody will ever answer.
                // Nothing is faked either way -- no callback, no response, no
                // telemetry; the flag simply reports what is actually here.
                //
                // BUT THIS SAME BYTE IS ALSO THE MAIN-MENU GATE, found
                // 2026-10-12 by guest-side disassembly (this project had been
                // chasing a black screen for days and never looked here):
                //
                //   0x12aefd8  ldrb w8, [x0, #0x4c1]
                //   0x12aefdc  cbz  w8, #0x12af014      ; flag==0 -> SKIP
                //   ...
                //   0x12af010  blr  x8                   ; obj->vtable[21](obj,2,0x60)
                //                                        ; loads ESportsMainMenu.xml
                //
                // The guest NEVER writes this byte itself: over all 4,459,271
                // decoded .text instructions there is exactly one store to
                // [Xn,#0x4c1], at 0x10f0990, and it targets sp. On a device
                // Cloudcell sets it during init. Here it is host-owned.
                //
                // ONE BYTE, TWO CONSUMERS, OPPOSITE POLARITY:
                //   0xab2c30  async-request gate  needs 0  (1 -> a request is
                //              issued through our stub, nobody ever calls its
                //              callback, pending sticks at 1, and every later
                //              request is skipped -- that was the ordinal-686
                //              wall, and why this was originally set to 0)
                //   0x12aefd8 main-menu gate      needs non-zero
                //
                // So a flat flip to 1 re-opens the 686 wedge. The separable
                // fix is to make the request stub actually COMPLETE, so pending
                // clears; that is the next piece of work, not this one.
                //
                // "menugate=1" in rr3-gfx.conf flips it anyway, as a bounded A/B,
                // because with the menu never loading every other observation
                // about the guest is second-hand. It fakes nothing: the menu
                // loader is the guest's own vtable[21] on an object that
                // already exists (ml-ptr-full 0x210dbf8920); only the gate
                // byte changes.
                //
                // Acceptance, fixed before running:
                //   menu-load reached  -> the gate was the blocker, and the
                //                         0xab2c30 hang must then be fixed by
                //                         completing the request, not by the flag
                //   guest wedges at ~686 again -> confirms the two are coupled
                //                         exactly as documented above
                const uint8_t menuGate = gfxMenuGateOpen() ? 1 : 0;
                reinterpret_cast<volatile uint8_t*>(s_ccBuf)[1217] = menuGate;
                cloudcell = reinterpret_cast<uint64_t>(s_ccBuf);
                *reinterpret_cast<volatile uintptr_t*>(ccGlobal) = cloudcell;
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    "create-cloudcell", 101, cloudcell);
                {
                    char line[192];
                    __builtin_snprintf(
                        line, sizeof(line),
                        "cc2-install: obj=%llx vtable=%llx member0x10=%llx slots=32",
                        (unsigned long long)(uintptr_t)s_cc2Buf,
                        (unsigned long long)(uintptr_t)s_cc2Vtable,
                        (unsigned long long)s_ccBuf[2]);
                    appendGuestBootLine(
                        "sdmc:/switch/rr3-native-rehost.guest-view.log",
                        line, 400, reinterpret_cast<uint64_t>(s_cc2Buf));
                }
            }
        }
        // Menu loader: GOT entry at ELF 0x1f6df50; delta = +0xCBA93C.
        // TWO levels of indirection:
        //   x23 = *(0x1f6df50)  = pointer to global variable
        //   x0  = *x23          = object pointer
        // The GOT entry is in RELRO; the global variable it points to is writable.
        constexpr uint64_t kMenuLoaderDelta = 0x00CBA93CULL;
        const uintptr_t gotEntry = renderTarget + kMenuLoaderDelta;
        const uintptr_t globalVarAddr =
            *reinterpret_cast<const uintptr_t*>(gotEntry);
        // Diagnostic: dump GOT entry value.
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            "ml-got-diag", 112,
            (static_cast<unsigned long long>(gotEntry & 0xFFFFFFFFULL) << 32) |
            (globalVarAddr & 0xFFFFFFFFULL));
        if (globalVarAddr != 0 && globalVarAddr > 0x100000000ULL) {
            uintptr_t menuLoader =
                *reinterpret_cast<const uintptr_t*>(globalVarAddr);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "ml-ptr-full", 115, menuLoader);
            if (menuLoader == 0 || menuLoader < 0x100000000ULL) {
                // Create new object.
                static uint64_t s_mlBuf[64] = {};
                static uint64_t s_mlVtable[32] = {};
                for (int i = 0; i < 32; ++i) {
                    s_mlVtable[i] = reinterpret_cast<uint64_t>(&menuLoaderStub);
                }
                s_mlBuf[0] = reinterpret_cast<uint64_t>(s_mlVtable);
                menuLoader = reinterpret_cast<uint64_t>(s_mlBuf);
                *reinterpret_cast<volatile uintptr_t*>(globalVarAddr) = menuLoader;
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    "create-menu-loader", 102, menuLoader);
            } else {
                // Object exists: ensure vtable is valid.
                volatile uint64_t* vtableSlot =
                    reinterpret_cast<volatile uint64_t*>(menuLoader);
                const uint64_t currentVtable = *vtableSlot;
                // WHICH implementation is in slot 21 decides everything once
                // the menu gate opens. Measured 2026-10-12: ml-ptr-full is
                // non-zero, so this branch runs, the guest's OWN vtable is
                // kept, and menuLoaderStub is never reached (create-menu-loader
                // and fix-menu-vtable both stay at 0 lines). With menugate=1
                // the guest therefore calls its real vtable[21] at 0x12af010
                // -- and that is what wedges on frame 0.
                //
                // Logging it is the only way to tell "the guest's own loader
                // hangs" from "ours was called and hung": both produce zero
                // menu-loader lines today.
                {
                    char diag[160];
                    if (currentVtable != 0 && currentVtable > 0x100000000ULL) {
                        auto** slots =
                            reinterpret_cast<void**>(currentVtable);
                        __builtin_snprintf(diag, sizeof(diag),
                            "menu-loader slot21=%p (guest own=%d, ours=%p)",
                            slots[21],
                            slots[21] == reinterpret_cast<void*>(&menuLoaderStub) ? 0 : 1,
                            reinterpret_cast<void*>(&menuLoaderStub));
                    } else {
                        __builtin_snprintf(diag, sizeof(diag),
                            "menu-loader vtable unusable (0x%llx)",
                            (unsigned long long)currentVtable);
                    }
                    appendGuestBootLine(
                        "sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "menu-loader-slot21", 117, menuLoader, diag);
                }
                // "mlstub=1": take slot 21 even though the guest's own vtable is
                // legal. Measured 2026-10-12 (menu2): slot21 = 0x21064d21e8,
                // guest own = 1, ours = 0x805f7c40 -- and with the gate open the
                // guest's own implementation hangs on frame 0. Until now the
                // "only fix it when invalid" rule meant this stub was never
                // reachable in ANY run, which is why menu-loader logged zero
                // lines for a week and that zero meant "never called", not
                // "never triggered".
                if (gfxForceMenuLoaderStub() && currentVtable != 0 &&
                    currentVtable > 0x100000000ULL) {
                    auto** slots = reinterpret_cast<void**>(currentVtable);
                    const void* previous = slots[21];
                    slots[21] = reinterpret_cast<void*>(&menuLoaderStub);
                    char forced[144];
                    __builtin_snprintf(forced, sizeof(forced),
                        "menu-loader slot21 FORCED ours=%p (was %p)", slots[21],
                        previous);
                    appendGuestBootLine(
                        "sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "force-menu-stub", 118, menuLoader, forced);
                }
                if (currentVtable == 0 || currentVtable < 0x100000000ULL) {
                    static uint64_t s_mlVtableFix[32] = {};
                    for (int i = 0; i < 32; ++i) {
                        s_mlVtableFix[i] = reinterpret_cast<uint64_t>(&menuLoaderStub);
                    }
                    *vtableSlot = reinterpret_cast<uint64_t>(s_mlVtableFix);
                    appendGuestBootLine(
                        "sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "fix-menu-vtable", 116,
                        (static_cast<unsigned long long>(menuLoader & 0xFFFFFFFFULL) << 32) |
                        (currentVtable & 0xFFFFFFFFULL));
                }
            }
        }
        // NOP patch removed: svcSetMemoryPermission fails on guest .text
        // (different memory block). The menu-load check at 0xdacf40 is
        // left intact; the fake cloudcell/menu-loader objects should be
        // sufficient for the guest to proceed.
    }

    // The frame loop itself lives in frameLoopDriver() at the end of this file,
    // so the same body can run on the main thread (the default, and the
    // historical behaviour) or on a guest worker thread when
    // sdmc:/switch/rr3-gfx.conf says "render-thread=worker".
    FrameLoopContext loop{};
    loop.probe = &probe;
    loop.jniEnvironment = jniEnvironment;
    loop.activityObject = activityObject;
    loop.renderTarget = renderTarget;
    loop.display = display;
    loop.surface = surface;
    loop.context = context;
    loop.progressPath = progressPath;
    loop.frames = 0;
    loop.lastGlError = 0;
    loop.done.store(false, std::memory_order_release);
    loop.worker = gfxRenderThreadIsWorker();
    {
        char diag[192];
        // flr= is the switch value, because WITHOUT it this log cannot answer
        // the question it exists to answer. render-call-pre and render-call-post
        // are gated on straddleOpen alone -- not on RR3_FRAME_LOOP_RENDER -- so
        // both appear whether or not the guest render was ever invoked. An
        // archive with flr=0 and a pre/post pair says nothing; with flr=1 the
        // same pair means the call happened and returned. Verified 2026-10-11:
        // gui3 recorded pre@4902 and post@4918 with no guest call at all.
        __builtin_snprintf(diag, sizeof(diag),
                           "renderThread=%s requested=%d backend=%s"
                           " render=0x%llx padPumpOn=driver flr=%d",
                           gfxRenderThreadName(), loop.worker ? 1 : 0,
                           gfxBackendName(),
                           (unsigned long long)renderTarget,
                           RR3_FRAME_LOOP_RENDER);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "frame-loop-driver", 284,
                            loop.worker ? 1 : 0, diag);
    }
    if (loop.worker) {
        // Guest thread, not a bare host pthread: pthread_bridge's start routine
        // installs the GuestTlsScope and attaches the census entry, which is
        // what makes "the render thread" attributable in census-ord.
        GuestThread renderThread{};
        const int createResult = guestPthreadCreate(&renderThread, nullptr,
                                                    frameLoopDriver, &loop);
        char diag[160];
        __builtin_snprintf(diag, sizeof(diag),
                           "rc=%d handle=0x%llx creator=bridge self=0x%llx"
                           " mainThreadWill=wait",
                           createResult, (unsigned long long)renderThread,
                           (unsigned long long)guestPthreadSelf());
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "frame-loop-worker-create", 284,
                            static_cast<unsigned long long>(renderThread), diag);
        if (createResult == 0) {
            // The main thread parks here and pumps appletMainLoop() so Home
            // button, Sleep Mode, and Close Software remain responsive on real
            // Switch hardware without touching padUpdate or guest GL state.
            while (!loop.done.load(std::memory_order_acquire)) {
                if (!appletMainLoop()) {
                    probe.frameLoopActive = false;
                    g_frameLoopExitReason = "applet-exit";
                }
                svcSleepThread(16666666LL); // ~60Hz
            }
        }
        else {
            // A worker that never started is not a result, it is a failed
            // experiment: fall back to the historical path and say so.
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "frame-loop-worker-fallback", 284,
                                static_cast<unsigned long long>(createResult),
                                "guestPthreadCreate failed; running on main");
            frameLoopDriver(&loop);
        }
    }
    else {
        frameLoopDriver(&loop);
    }
    const uint64_t frames = loop.frames;
    // Covers the PLUS exit and any other route out of the while condition; the
    // two break sites inside the driver have already logged with their own site
    // names, so a duplicate line here is the signal that the loop left via the
    // condition rather than a break.
    logFrameLoopExit(g_frameLoopExitReason, "loop-condition", frames, probe,
                     renderTarget);
    g_samplerPhase.store(kSamplerPhaseExited, std::memory_order_relaxed);
    probe.framesRendered = frames;
    writeGuestViewState(progressPath, renderTarget, 79);
    {
        const GuestActivitySnapshot snap = readGuestActivitySnapshot(renderTarget);
        const GuestViewGlStats stats = guestViewGlStats();
        probe.activityObject = snap.activity;
        probe.activityGlCreated = snap.glObjectsCreated;
        probe.activityLandscape = snap.isLandscape;
        probe.activityPaused = snap.paused;
        probe.activityFrameState = static_cast<uint32_t>(snap.frameState);
        probe.activitySplashFrames = static_cast<uint32_t>(snap.splashFrames);
        probe.activityWidth = snap.width;
        probe.activityHeight = snap.height;
        probe.glClears = stats.clears;
        probe.glDrawArrays = stats.drawArrays;
        probe.glDrawElements = stats.drawElements;
        probe.glTexImage = stats.texImage2D;
        probe.glCompressedTex = stats.compressedTexImage2D;
        probe.glBindFbo = stats.bindFramebuffer;
        probe.glUseProgram = stats.useProgram;
    }
    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "frame-loop-exit", 71, frames);
    }

    // Guest workers still execute guest code after PLUS. Destroying the EGL
    // context they use races and was the round-9 leave-app error path.
    const unsigned int liveThreads = guestPthreadLiveCount();
    if (liveThreads != 0) {
        if (progressPath != nullptr) {
            writeGuestBootProgress(progressPath, "view-egl-keep-workers", 75,
                                   liveThreads);
        }
        if (progressPath != nullptr) {
            writeGuestBootProgress(
                progressPath, probe.swapped ? "guest-view-complete"
                                            : "guest-view-swap-failed",
                3, static_cast<unsigned long long>(renderTarget));
        }
        return probe;
    }

    // Only destroy host GL objects when liveThreads == 0 and this thread
    // exclusively owns the EGL context right before releaseEgl.
    if (eglGetCurrentContext() == EGL_NO_CONTEXT &&
        display != EGL_NO_DISPLAY && context != EGL_NO_CONTEXT) {
        if (eglMakeCurrent(display, surface, surface, context) == EGL_TRUE) {
            guestViewSetGlContextOwner(static_cast<uint32_t>(threadGetCurHandle()));
        }
    }
    if (eglGetCurrentContext() != EGL_NO_CONTEXT) {
        rr3::releaseBootSplashGl();
        rr3::releaseGuestMoneyOverlayGl();
        rr3::releaseCasSharpenGl();
        rr3::guestViewReleaseDepthCaptureGl();
    }

    writeGuestBootProgress(progressPath, "view-egl-release-enter", 51, 0);
    releaseEgl(display, surface, context);
    if (progressPath != nullptr) {
        writeGuestBootProgress(
            progressPath, probe.swapped ? "guest-view-complete" : "guest-view-swap-failed",
            3, static_cast<unsigned long long>(renderTarget));
    }
    return probe;
}

namespace {

// ---------------------------------------------------------------------------
// The download-phase gate, read directly.
//
// The guest decides "I am still downloading" at ELF 0x12ad2e0
// (FDE [0x12ad2e0, 0x12ad3b0)). That function is the tail of the string
// "startMusic disabled during download" (0x3902ff), which is the only
// thing the guest says while it is stuck, so the gate it evaluates is the
// thing that has to be open:
//
//   12ad2ec  adrp x8, #0x1f6d000
//   12ad2f0  ldr  x8, [x8, #0x5d8]     x8 = *(0x1f6d5d8)  the GOT slot
//   12ad2f4  ldr  x8, [x8]             x8 = *x8          ONE MORE LEVEL
//   12ad2f8  cbz x8, #0x12ad318       null  -> "downloading"
//   12ad2fc  mov  w9, #0x518
//   12ad300  movk w9, #1, lsl #16      w9 = 0x10518
//   12ad304  ldr  x8, [x8, x9]         x8 = x8[0x10518]   the service
//   12ad308  cbz x8, #0x12ad318       null  -> "downloading"
//   12ad30c  ldp  x8, x9, [x8, #0xd8]  begin/end of the queue
//   12ad310  cmp  x9, x8
//   12ad314  b.eq #0x12ad32c           equal -> the OK path
//
// TWO LEVELS, NOT ONE. The asset-singleton probe lower down in this file
// used to read the field at dlEngine+0x10518 -- one level too high -- and
// concluded "the field is null, so branch 2". The value the guest branches
// on is *(*(0x1f6d5d8)), and that value had never been read by anything.
//
// The queue holds ASSET-LIST FILE NAMES ("asset_list_base.txt" and
// friends), not asset files: it is the list of files the guest wanted and
// could not find.
//
// The two vtable words are read as well, because they are the proof that
// the relocations were applied. Both are R_AARCH64_RELATIVE in the file
// (addends 0xbe25dc and 0xbec6d4), so at run time they must read
// bias+0xbe25dc and bias+0xbec6d4. A bare addend means the image was
// relocated wrong; a zero means the vtable was never built.
constexpr uint64_t kDlGotSlotElfVa = 0x1F6D5D8ULL;
constexpr uint64_t kDlEngineGlobalElfVa = 0x1FB2688ULL;
constexpr uint64_t kDlServiceOffset = 0x10518ULL;
constexpr uint64_t kDlQueueBeginOffset = 0xD8ULL;
constexpr uint64_t kDlQueueEndOffset = 0xE0ULL;
constexpr uint64_t kDlAdsSlot10ElfVa = 0x1E54560ULL;
constexpr uint64_t kDlAdsSlot38ElfVa = 0x1E54588ULL;
// A libc++ std::string is 24 bytes and the queue is a vector of them.
constexpr uint64_t kDlStringBytes = 0x18ULL;
constexpr size_t kDlQueueStringsShown = 8;
constexpr size_t kDlNameLimit = 40;
constexpr unsigned kDlMaxLines = 200;
// The heartbeat, in milliseconds.
//
// 1 Hz. The carrier thread ticks at 75 ms (kSamplerIntervalNs), so this is
// roughly every 13th tick; the check is on the wall clock rather than on a
// tick count, so a starved carrier produces a LONGER gap rather than a
// burst of catch-up samples.
constexpr uint64_t kDlHeartbeatMs = 1000;
// A guest pointer worth dereferencing. Deliberately wide: the gate exists
// to keep a wild value from turning a diagnostic into a segfault, not to
// judge whether the value is "valid".
constexpr uintptr_t kDlPlausibleLo = 0x10000ULL;
constexpr uintptr_t kDlPlausibleHi = 0x0000800000000000ULL;

// One 64-bit word out of guest memory, or "not readable".
struct DlWord {
    uint64_t value{};
    bool readable{};
};

// A guest pointer that is safe to dereference.
//
// guestImageContains() is the loader's own answer for the image-relative
// addresses (the GOT slot, the engine global, the two relocation words):
// it is exact, and it is the only test here that can say "this is mapped".
//
// The pointer-chased addresses are NOT in the image, and the image test can
// only ever answer "no" for them. The engine object is a heap allocation
// (the last run measured eng=0x210d8c6040 while the guest image ended at
// 0x21087417a99), the AssetDownloadService is a heap object too, and so is
// the queue. For those, the test that actually keeps the process alive is
// a plausibility gate on the pointer: non-zero, above the first page and
// inside the 48-bit user address space. Every pointer that reaches here
// was read out of memory the guest itself wrote, so it is a pointer the
// guest believes in; the gate is here so that a wild value cannot turn a
// diagnostic into a segfault.
//
// A refused read is reported as "unmapped" and NEVER as a value, so a
// skipped read can never be mistaken for a reading.
bool dlPointerPlausible(uintptr_t address) {
    return address >= kDlPlausibleLo && address < kDlPlausibleHi;
}

// Is this address actually mapped and readable RIGHT NOW?
//
// The plausibility gate above says "this is a pointer-shaped value"; it
// does NOT say the page exists. That was tolerable while the probe ran
// inside the render frame loop, on the guest's own thread, at a point
// where the guest was between frames.
//
// It stopped being tolerable when the probe moved to a host thread
// (2026-10-20): the probe now reads guest memory CONCURRENTLY with a
// guest that is running, and a heap object the guest is in the middle of
// freeing is a pointer-shaped value pointing at a page that is no longer
// there. Dereferencing it faults the whole process, and a diagnostic that
// can crash the run it is measuring is worse than no diagnostic.
//
// So the heap reads ask the kernel, with the SAME query the census uses
// for guest stack words (pthread_bridge.cpp, censusReadStackWord):
// svcQueryMemory, then a Perm_R check. A page that is not mapped, or is
// mapped without read permission, is reported as "unmapped" -- refused,
// never a value.
//
// The image-relative reads do not need this: guestImageContains() is
// already exact, and those pages are mapped for the whole run.
//
// ONE PAGE CACHED, and the reason is the syscall cost. This runs on a
// 75 ms tick and reads a queue of up to eight std::strings, each up to
// 24 bytes long; a per-byte query would be ~200 svcQueryMemory calls
// per sample, i.e. thousands of syscalls a second from a thread that
// also does a pause/context/resume round trip on the guest. The last
// queried page is remembered, so a string's bytes cost ONE query
// instead of twenty-four, and the whole sample costs a handful.
//
// Thread-confined by construction: only the sampler thread calls the
// probe, and it is the only caller of these helpers.
std::atomic<uint64_t> g_dlReadableGen{1};

bool dlMemoryReadable(uintptr_t address) {
    constexpr uintptr_t kPageMask = ~static_cast<uintptr_t>(0xFFF);
    const uintptr_t page = address & kPageMask;
    const uint64_t curGen = g_dlReadableGen.load(std::memory_order_relaxed);
    static uintptr_t s_cachedPage = 0;
    static bool s_cachedReadable = false;
    static uint64_t s_cachedGen = 0;
    if (s_cachedGen == curGen && page == s_cachedPage) {
        return s_cachedReadable;
    }
    MemoryInfo info{};
    u32 pageInfo = 0;
    bool readable = false;
    if (R_FAILED(svcQueryMemory(&info, &pageInfo, static_cast<u64>(address)))) {
        readable = false;
    } else {
        readable = (info.perm & Perm_R) != 0;
    }
    s_cachedPage = page;
    s_cachedReadable = readable;
    s_cachedGen = curGen;
    return readable;
}

// Is the whole range [address, address+length) readable?
//
// A range can straddle two pages, and both have to be readable, so this
// asks about each end. The middle of a range that is mapped at both ends
// and is at most a page or two long is mapped too; the caller only ever
// passes a std::string's own storage, which is a single allocation.
bool dlRangeReadable(uintptr_t address, size_t length) {
    if (length == 0) {
        return true;
    }
    if (!dlMemoryReadable(address)) {
        return false;
    }
    const uintptr_t last = address + length - 1;
    return dlMemoryReadable(last);
}

DlWord readDlWord(uintptr_t address) {
    DlWord out{};
    if (address == 0) {
        return out;
    }
    if (guestImageContains(address, sizeof(uint64_t))) {
        out.value = *reinterpret_cast<const volatile uint64_t*>(address);
        out.readable = true;
        return out;
    }
    if (!dlPointerPlausible(address) ||
        !dlRangeReadable(address, sizeof(uint64_t))) {
        return out;
    }
    out.value = *reinterpret_cast<const volatile uint64_t*>(address);
    out.readable = true;
    return out;
}

bool readDlByte(uintptr_t address, uint8_t& out) {
    if (address == 0) {
        return false;
    }
    if (!guestImageContains(address, 1)) {
        if (!dlPointerPlausible(address) || !dlMemoryReadable(address)) {
            return false;
        }
    }
    out = *reinterpret_cast<const volatile uint8_t*>(address);
    return true;
}

// One libc++ std::string, decoded.
//
// The layout is the one this binary uses, confirmed by scanning the
// initialised string objects in .data.rel.ro: three of them carry a tag
// byte of 0x20, 0x20 and 0x2c for inline texts of 16, 16 and 22
// characters, i.e. the tag holds `size << 1` for a SHORT (SSO) string. The
// same three objects would read as 32, 32 and 44 characters under the
// other convention, and none of them matches it, so the encoding here is
// settled rather than assumed.
//
//   tag bit 0 set  -> heap: length at +0x08, character pointer at +0x10
//   tag bit 0 clear-> short: characters at +1, length = tag >> 1
//
// The length is NOT trusted for the bounds: the copy stops at the NUL, which
// the allocator guarantees is inside the buffer. That is what keeps a wrong
// length from reading past the end of the string's own storage. The heap
// branch additionally refuses a length outside (0, 4096] BEFORE it touches
// the character pointer, so an object whose tag was misread as "heap" cannot
// turn the inline text into a wild pointer.
constexpr size_t kDlInlineMax = 23;
constexpr unsigned long long kDlMaxStringLength = 4096;
struct DlString {
    bool ok{};
    bool heap{};
    unsigned size{};
    char text[kDlNameLimit + 1]{};
};

DlString decodeDlString(uintptr_t object) {
    DlString out{};
    uint8_t tag = 0;
    if (!readDlByte(object, tag)) {
        return out;
    }
    out.ok = true;
    out.heap = (tag & 1) != 0;
    if (!out.heap) {
        out.size = static_cast<unsigned>(tag >> 1);
        const size_t limit = out.size < kDlInlineMax
                                 ? out.size
                                 : (kDlInlineMax < kDlNameLimit ? kDlInlineMax
                                                              : kDlNameLimit);
        // The whole inline storage is checked ONCE, not byte by byte: the
        // readability guard is a kernel query, and a queue of eight strings
        // would otherwise cost ~200 queries a sample.
        if (!dlRangeReadable(object + 1, limit)) {
            out.ok = false;
            out.text[0] = '\0';
            return out;
        }
        for (size_t i = 0; i < limit; ++i) {
            const uint8_t c = *reinterpret_cast<const volatile uint8_t*>(
                object + 1 + i);
            if (c == 0) {
                break;
            }
            out.text[i] = static_cast<char>(c);
        }
        out.text[limit] = '\0';
        return out;
    }
    const DlWord sizeWord = readDlWord(object + 0x08);
    if (!sizeWord.readable || sizeWord.value == 0 ||
        sizeWord.value > kDlMaxStringLength) {
        // A length outside the range means the tag was misread, so the
        // character pointer is NOT touched: reading it would be reading
        // whatever the inline text happens to spell.
        out.ok = false;
        return out;
    }
    const DlWord dataWord = readDlWord(object + 0x10);
    if (!dataWord.readable || dataWord.value == 0) {
        out.ok = false;
        return out;
    }
    out.size = static_cast<unsigned>(sizeWord.value);
    const size_t limit = out.size < kDlNameLimit ? out.size : kDlNameLimit;
    if (!dlRangeReadable(static_cast<uintptr_t>(dataWord.value), limit)) {
        out.ok = false;
        return out;
    }
    for (size_t i = 0; i < limit; ++i) {
        const uint8_t c = *reinterpret_cast<const volatile uint8_t*>(
            static_cast<uintptr_t>(dataWord.value) + i);
        if (c == 0) {
            break;
        }
        out.text[i] = static_cast<char>(c);
    }
    out.text[limit] = '\0';
    return out;
}

// Formats a guest value. A pointer that lands inside the image is printed
// relative to the bias ("rr3+0x...") so a relocated pointer and an
// unrelocated one can never be confused; anything else is printed raw. A
// value that could not be read is printed "unmapped" and never as a number.
void formatDlValue(char* out, size_t capacity, uintptr_t bias, uintptr_t span,
                   DlWord word) {
    if (!word.readable) {
        __builtin_snprintf(out, capacity, "unmapped");
        return;
    }
    if (bias != 0 && span != 0 && word.value >= bias &&
        (word.value - bias) < span) {
        __builtin_snprintf(out, capacity, "rr3+0x%llx",
                           static_cast<unsigned long long>(word.value - bias));
        return;
    }
    __builtin_snprintf(out, capacity, "0x%llx",
                       static_cast<unsigned long long>(word.value));
}

// The state the probe compares between samples.
struct DlGateState {
    uint64_t gotEng{};
    uint64_t eng{};
    uint64_t svc{};
    uint64_t svcVptr{};
    uint64_t qBeg{};
    uint64_t qEnd{};
    uint64_t qCount{};
    uint64_t slot10{};
    uint64_t slot38{};
    uint32_t readable{};
    char names[kDlQueueStringsShown][kDlNameLimit + 1]{};
};

bool dlGateStateEqual(const DlGateState& a, const DlGateState& b) {
    if (a.gotEng != b.gotEng || a.eng != b.eng || a.svc != b.svc ||
        a.svcVptr != b.svcVptr || a.qBeg != b.qBeg || a.qEnd != b.qEnd ||
        a.qCount != b.qCount || a.slot10 != b.slot10 ||
        a.slot38 != b.slot38 || a.readable != b.readable) {
        return false;
    }
    for (size_t i = 0; i < kDlQueueStringsShown; ++i) {
        if (std::strcmp(a.names[i], b.names[i]) != 0) {
            return false;
        }
    }
    return true;
}

// Polls the download-phase gate and logs it.
//
// CHANGE-TRIGGERED, with the FIRST sample always logged. A fixed schedule
// would report "never" for a value that merely arrived after the last
// sample, and "the probe never ran" has to be distinguishable from "every
// value is zero" -- which is why the first line is emitted unconditionally
// even when everything reads 0.
//
// BUT the change-trigger alone is not enough for the question this probe
// exists to answer, and the difference is the whole point of the move.
//
// WHY IT MOVED (2026-10-20). The probe used to run under
// `if ((frames % 240) == 0)` in the render frame loop, and the frame loop
// DIED at frame 2. So the probe sampled EXACTLY ONCE per run, at f=0, and
// that one reading could not distinguish "the AssetDownloadService was
// never created" from "the probe stopped sampling before the service was
// created". One reading is not a time series.
//
// It now runs on a HOST THREAD that keeps ticking after the frame loop
// dies, so `svc` is observed over TIME. The carrier is samplerWorker() in
// this file -- a raw libnx threadCreate thread, NOT a guest pthread thread
// (a thread created through the guest pthread bridge never gets scheduled
// out of svcSleepThread on Eden, so it cannot be used for this). That
// thread is PROVEN to survive the collapse: the 20261020-171259-eden-loopboth
// archive has 88 `phase=sampler-flush` lines with the last one at the very
// end of a 300 s run whose frame loop stopped at frame 2.
//
// The root-pc-sampler thread in pthread_bridge.cpp would be the other
// candidate, but its body is in a file this change does not own and there
// is no seam into it from here.
//
// EMISSION. Two triggers:
//   1. the sampled STATE changed -- reported on the very next tick
//      (<=75 ms), so a change is never hidden behind the heartbeat;
//   2. a 1 s HEARTBEAT, so the log is a time series even when nothing
//      changes. Without it the probe would print one line and be
//      indistinguishable from the frame-0 sample it replaced.
//
// The heartbeat is what makes "was the service ever created" answerable:
// a series of svc=0x0 readings across the whole run is a statement about
// the whole run, and one reading is a statement about one instant.
//
// `f=` is the emitted-line index, 0-based, so consecutive lines are
// consecutive samples. It used to be the render frame counter, which is
// meaningless off the frame loop.
//
// Capped at kDlMaxLines lines for the whole run.
void pollDownloadPhaseGate() {
    g_dlReadableGen.fetch_add(1, std::memory_order_relaxed);
    static unsigned s_lines = 0;
    static bool s_emitted = false;
    static DlGateState s_last{};
    static uint64_t s_lastEmitTick = 0;

    if (s_lines >= kDlMaxLines) {
        return;
    }

    const uintptr_t bias = static_cast<uintptr_t>(resolveMainImageLoadBias());
    const uintptr_t span = static_cast<uintptr_t>(resolveMainImageSpanBytes());

    DlGateState current{};
    const DlWord got = readDlWord(bias + kDlGotSlotElfVa);
    const DlWord engWord = readDlWord(bias + kDlEngineGlobalElfVa);
    const uint64_t eng = engWord.readable ? engWord.value : 0;
    const DlWord svcWord = readDlWord(
        static_cast<uintptr_t>(eng + kDlServiceOffset));
    const uint64_t svc = (eng != 0 && svcWord.readable) ? svcWord.value : 0;
    const DlWord vptrWord = readDlWord(static_cast<uintptr_t>(svc));
    const DlWord begWord = readDlWord(
        static_cast<uintptr_t>(svc + kDlQueueBeginOffset));
    const DlWord endWord = readDlWord(
        static_cast<uintptr_t>(svc + kDlQueueEndOffset));
    const DlWord slot10Word = readDlWord(bias + kDlAdsSlot10ElfVa);
    const DlWord slot38Word = readDlWord(bias + kDlAdsSlot38ElfVa);

    const uint64_t qBeg = (svc != 0 && begWord.readable) ? begWord.value : 0;
    const uint64_t qEnd = (svc != 0 && endWord.readable) ? endWord.value : 0;
    const uint64_t qCount =
        (qBeg != 0 && qEnd != 0 && qEnd >= qBeg)
            ? (qEnd - qBeg) / kDlStringBytes
            : 0;

    current.gotEng = got.readable ? got.value : 0;
    current.eng = eng;
    current.svc = svc;
    current.svcVptr = vptrWord.readable ? vptrWord.value : 0;
    current.qBeg = qBeg;
    current.qEnd = qEnd;
    current.qCount = qCount;
    current.slot10 = slot10Word.readable ? slot10Word.value : 0;
    current.slot38 = slot38Word.readable ? slot38Word.value : 0;
    uint32_t flags = 0;
    flags |= got.readable ? 1u : 0u;
    flags |= engWord.readable ? 2u : 0u;
    flags |= svcWord.readable ? 4u : 0u;
    flags |= vptrWord.readable ? 8u : 0u;
    flags |= begWord.readable ? 16u : 0u;
    flags |= endWord.readable ? 32u : 0u;
    flags |= slot10Word.readable ? 64u : 0u;
    flags |= slot38Word.readable ? 128u : 0u;
    current.readable = flags;

    // The queue entries, up to eight of them.
    for (uint64_t i = 0; i < qCount && i < kDlQueueStringsShown; ++i) {
        const uintptr_t object =
            static_cast<uintptr_t>(qBeg + i * kDlStringBytes);
        const DlString decoded = decodeDlString(object);
        if (!decoded.ok) {
            std::snprintf(current.names[i], kDlNameLimit + 1, "<unreadable>");
        } else {
            std::snprintf(current.names[i], kDlNameLimit + 1, "%s", decoded.text);
        }
    }

    // Two triggers: a state change, and the 1 s heartbeat. The heartbeat is
    // what makes this a time series rather than the single frame-0 reading
    // it replaced.
    //
    // armGetSystemTick() is the same monotonic clock the rest of this file
    // uses (armGetSystemTickFreq()), so the cadence is wall-clock and does
    // not depend on how often the carrier thread is actually scheduled.
    const uint64_t nowTick = armGetSystemTick();
    const uint64_t tickFreq = armGetSystemTickFreq();
    const uint64_t elapsedMs = (nowTick - s_lastEmitTick) * 1000ULL /
                               (tickFreq != 0 ? tickFreq : 1);
    const bool heartbeatDue = s_emitted && elapsedMs >= kDlHeartbeatMs;
    if (s_emitted && !heartbeatDue && dlGateStateEqual(current, s_last)) {
        return;
    }
    s_emitted = true;
    s_last = current;
    s_lastEmitTick = nowTick;
    ++s_lines;

    char gotText[32];
    char engText[32];
    char svcText[32];
    char vptrText[32];
    char begText[32];
    char endText[32];
    char slot10Text[32];
    char slot38Text[32];
    formatDlValue(gotText, sizeof(gotText), bias, span, got);
    formatDlValue(engText, sizeof(engText), bias, span, engWord);
    formatDlValue(svcText, sizeof(svcText), bias, span, svcWord);
    formatDlValue(vptrText, sizeof(vptrText), bias, span, vptrWord);
    formatDlValue(begText, sizeof(begText), bias, span, begWord);
    formatDlValue(endText, sizeof(endText), bias, span, endWord);
    formatDlValue(slot10Text, sizeof(slot10Text), bias, span, slot10Word);
    formatDlValue(slot38Text, sizeof(slot38Text), bias, span, slot38Word);

    // The names, as q0="..." q1="..." ...
    char namePart[kDlQueueStringsShown * (kDlNameLimit + 16)]{};
    size_t nameUsed = 0;
    const size_t shown =
        (qCount > 0) ? static_cast<size_t>(qCount < kDlQueueStringsShown
                                               ? qCount
                                               : kDlQueueStringsShown)
                      : 1;
    for (size_t i = 0; i < shown; ++i) {
        const char* text = (qCount > 0) ? current.names[i] : "-";
        const int written = __builtin_snprintf(
            namePart + nameUsed, sizeof(namePart) - nameUsed, " q%zu=\"%s\"", i,
            text);
        if (written < 0 ||
            static_cast<size_t>(written) >= sizeof(namePart) - nameUsed) {
            break;
        }
        nameUsed += static_cast<size_t>(written);
    }

    char line[1200];
    // f= is the emitted-line index (0-based), so consecutive lines are
    // consecutive samples. It used to be the render frame counter, which
    // does not exist off the frame loop.
    __builtin_snprintf(
        line, sizeof(line),
        "dlgate: f=%llu bias=0x%llx gotEng=%s eng=%s svc=%s svcV=%s"
        " qBeg=%s qEnd=%s qCount=%llu slot10=%s slot38=%s%s",
        static_cast<unsigned long long>(s_lines - 1),
        static_cast<unsigned long long>(bias),
        gotText, engText, svcText, vptrText, begText, endText,
        static_cast<unsigned long long>(qCount), slot10Text, slot38Text,
        namePart);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        line, 77, 0);
}

// ---------------------------------------------------------------------------
// THE MENU GATE: ALL FOUR TERMS, ONE LINE, GUARDED READS.
//
// WHY THIS EXISTS. The "cc-cell-poll" line further up is the only thing that
// has ever reported the menu gate, and it reports ONCE per run: it lives
// under `if ((frames % 240) == 0)` inside the render frame loop, and the
// guest's frame loop stops around frame 120 (gfx-stats frames=120 in archive
// 20261021-165010-eden-netanswer2), so the only sample it ever takes is the
// frame-0 one -- BEFORE the guest's own Cloudcell constructor has run
// (0x1cbe028 -> 0x1cbe218 is what sets Cloudcell+0x4c1 to 1). A reading taken
// before the thing it measures exists is not a measurement of the gate.
//
// It also reads with NO guard at all ("NO RANGE CHECK AT RUNTIME, ON
// ANYTHING"), which is a second and independent defect: an unguarded
// dereference of a pointer the guest owns is the one thing that can take the
// whole run down.
//
// THE GATE, DISASSEMBLED (guest 0x12aea7c, the body onViewRenderJNI
// tail-calls; the export is at 0x12b3614):
//
//   0x12aefb4  adrp x23, #0x1f6d000
//   0x12aefb8  ldr  x23, [x23, #0xf50]   ; x23 = *(GOT 0x1f6df50)
//   0x12aefc0  ldr  x8, [x23]             ; TERM 1: the menu-loader object
//   0x12aefc4  cbz  x8, #0x12af014        ;        must be NON-NULL
//   0x12aefc8  adrp x8, #0x1f6d000
//   0x12aeccc  ldr  x8, [x8, #0x5d0]      ; x8 = *(GOT 0x1f6d5d0)
//   0x12aefd0  ldr  x0, [x8]              ; x0 = the Cloudcell object
//   0x12aefd4  cbz  x0, #0x12af014        ; TERM 2: must be NON-NULL
//   0x12aefd8  ldrb w8, [x0, #0x4c1]      ; TERM 3: Cloudcell+0x4c1 NON-ZERO
//   0x12aefdc  cbz  w8, #0x12af014
//   0x12aefe0  ldr  x8, [x0] ; ldr x8, [x8, #0x30] ; blr x8   ; vtable slot 6
//   0x12aeff0  ldr  x8, [x0] ; ldr x8, [x8, #0x88] ; blr x8   ; vtable slot 17
//   0x12aeff8  tbnz w0, #0, #0x12af014    ; TERM 4: low bit of slot 17 CLEAR
//   0x12aeffc  ldr  x0, [x23] ; mov w1, #2 ; mov w2, #0x60
//   0x12af008  ldr  x8, [x0] ; ldr x8, [x8, #0xa8] ; blr x8 ; vtable slot 21
//
// TERM 4 IS NOT A BOOL METHOD. The Cloudcell object's vtable ADDRESS POINT is
// 0x1f63b58: the constructor at 0x1cbe290 stores `*(GOT 0x1f7dfd8) + 0x10` at
// offset 0, and GOT 0x1f7dfd8 is an R_AARCH64_RELATIVE relocation whose
// addend is 0x1f63b48. Slot 17 is therefore the word at 0x1f63b58 + 0x88 =
// 0x1f63be0, which relocates to 0x1cbfad4:
//
//   0x1cbfad4  ldr x0, [x0, #0x280] ; ret
//
// so slot 17 returns the POINTER at Cloudcell+0x280 and the gate tests that
// pointer's LOW BIT. The fourth term is literally "the low bit of
// *(Cloudcell+0x280) is 0". The host can read that word directly instead of
// calling guest code across a thread boundary.
//
// x23 IS NOT A RENDER-TARGET FIELD. It is the global cell at .bss 0x1fb5bf8
// (GOT 0x1f6df50 -> .bss 0x1fb5bf8, R_AARCH64_RELATIVE), and [x23] is the
// menu-loader object stored in it. The render target's own fields -- the
// activity, the container and the renderer that readGuestActivitySnapshot()
// resolves -- are NOT what this gate reads.
//
// THE ADDRESSES. bias is the loader's own (resolveMainImageLoadBias), so
// bias + <ELF vaddr> is the SAME runtime address the guest's own code
// reaches. MEASURED, archive 20261021-165010-eden-netanswer2:
//   cc-got-diag : GOT slot low32 0x092f05d0 = bias+0x1f6d5d0, and it holds
//                 the .bss cell whose low32 is 0x09349e98 = bias+0x1fc6e98
//   ml-got-diag : GOT slot low32 0x092f0f50 = bias+0x1f6df50, and it holds
//                 the .bss cell whose low32 is 0x09338bf8 = bias+0x1fb5bf8
// So the two chains below are the guest's own two chains, and the objects
// they end at are heap objects, not image addresses.
constexpr uint64_t kMenuGateLoaderGotElfVa = 0x1F6DF50ULL;
constexpr uint64_t kMenuGateCloudGotElfVa  = 0x1F6D5D0ULL;
// The .bss CELLS those two GOT slots point at. Both are R_AARCH64_RELATIVE
// relocations whose addend is the cell, so the slot holds loadBias + cell
// after the loader runs; the probeResolveCell() call accepts that form and
// the unrelocated one, and says which it saw.
constexpr uint64_t kMenuGateLoaderCellElfVa = 0x1FB5BF8ULL;
constexpr uint64_t kMenuGateCloudCellElfVa  = 0x1FC6E98ULL;
// The Cloudcell object's own fields the gate reads.
constexpr uint64_t kMenuGateCloudWord280Off = 0x280ULL;
constexpr uint64_t kMenuGateCloudFlag4c1Off = 0x4C1ULL;
// The menu-loader's vtable slot 21 -- the call the gate makes when it opens.
constexpr uint64_t kMenuGateLoaderSlot21Off = 0xA8ULL;
// The guest's own 64-bit window, as a radius around the image bias: the
// guest's mappings sit either side of the image and the host's own code and
// heap do not. It is the SAME window cc_http_request.cpp's guestReadable()
// uses, so the project has one definition of "inside the guest".
constexpr uint64_t kGuestWindowRadius = 0x1000000000ULL;

// ===========================================================================
// THE TRUSTED READ, AND THE TWO PROBES BUILT ON IT.
//
// Everything below reads the guest through ONE primitive, and every value
// that comes out of it carries the provenance that makes it believable.
//
// WHAT WENT WRONG WITH THE PROBES ABOVE, precisely:
//
//   1. THEY PRINTED A NUMBER WITH NO OK FLAG. The menu-asset line's `mgr=`
//      and `cg=` had NO read flag at all, so `mgr=0` could not be
//      distinguished from "the manager pointer could not be read" -- and
//      those are not the same observation. The one value that "contradicts"
//      the confirmed constructor call is exactly the value the line could
//      not vouch for.
//
//   2. THEY USED '?' AS A VALUE. A term that could not be read came out as
//      '?', and so did the gate verdict. A reader skimming a log cannot
//      tell a '?' from a typo, and "could not be read" and "the gate is
//      closed" are different claims that the old line collapsed into one
//      token.
//
//   3. THEY READ ONCE. A single volatile load is a snapshot, and this probe
//      runs on a host thread CONCURRENTLY with a guest that is running, so
//      a torn read was reported as a value.
//
//   4. THEY REFUSED EVERYTHING THE KERNEL COULD NOT SEE. The old helpers
//      required svcQueryMemory to report Perm_R before ANY read --
//      including for addresses inside the guest image, where the loader's
//      own PT_LOAD table is the exact answer and costs no syscall at all.
//      A refusal is not a value, but a refusal that is wrong in the
//      direction of "unreadable" is how a field the guest plainly wrote
//      comes out as "could not be read".
//
//   5. THEIR CHANGE FILTERS COMPARED VALUES ONLY. A field that went from
//      "unreadable" to "readable, and the value happens to be 0" compared
//      EQUAL, so the probe stayed silent across exactly the transition a
//      reader is waiting for.
//
// WHAT THIS PRIMITIVE GUARANTEES, per field:
//   ok      the read happened AND the two volatile loads agreed
//   reason  why it did not: null | align | outside-guest | unmapped |
//           mismatch | no-bias
//   map     what proved the page was there: img (the loader's own PT_LOAD
//           table) | kern (svcQueryMemory reported Perm_R) | none
//
// TWO INDEPENDENT INSTRUMENTS, for every field, positive or negative:
//   1. the mapping test, and
//   2. the DOUBLE VOLATILE LOAD, whose two halves must agree.
//
// THE POSITIVE CONTROL is a .rodata constant whose bytes are known from the
// file on disk: "EventMapScreen" at 0x3fcc66. A probe that reads it back
// correctly has PROVED that its read path works. One that does not has
// proved that nothing else it says can be believed -- which is why the
// control's verdict rides on every line.
// ===========================================================================

enum class ProbeMap : uint8_t {
    kNone = 0,
    kImage = 1,   // the loader's own PT_LOAD table says so (exact, no syscall)
    kKernel = 2,  // svcQueryMemory reported Perm_R
};

struct ProbeValue {
    bool ok{};
    ProbeMap map{};
    const char* reason{"unread"};
    uint64_t value{};
};

// The kernel's page query, cached.
//
// EIGHT entries, direct-mapped by page. The cache is FLUSHED at the start of
// every sample, so a stale answer lives at most one sample: the guest frees
// heap pages, and a page that was readable a second ago can be gone now.
//
// The flush is what makes the cache safe rather than merely fast. The
// project's own measurement (docs/compose/spec/unblock-menu-loading.md) is
// that a probe spending ~1500 svcQueryMemory calls dropped a run to 3120
// frames; a sample here costs a handful.
//
// The entries are single 64-bit words so that the sampler thread and the
// guest's frame carrier can share the cache without tearing it: the page
// identity and the verdict live in one atomic word.
//
//   bits [63:2]  page identity (address >> 12)
//   bit  [1]     readable
//   bit  [0]     1 = "not readable" (so the word is never 0 when valid)
//   value 0      empty slot
constexpr size_t kProbePageSlots = 8;
uint64_t g_probePages[kProbePageSlots] = {0};

void probeFlushPageCache() {
    for (size_t index = 0; index < kProbePageSlots; ++index) {
        __atomic_store_n(&g_probePages[index], 0ULL, __ATOMIC_RELAXED);
    }
}

bool probeKernelPageInfo(uintptr_t address, bool* isNativeHeapOut) {
    const uintptr_t page = address & ~static_cast<uintptr_t>(0xFFF);
    const uint64_t pageId = static_cast<uint64_t>(page) >> 12;
    const size_t slot = static_cast<size_t>(pageId % kProbePageSlots);
    const uint64_t cached = __atomic_load_n(&g_probePages[slot], __ATOMIC_RELAXED);
    if (cached != 0 && (cached >> 3) == pageId) {
        if (isNativeHeapOut != nullptr) {
            *isNativeHeapOut = (cached & 4ULL) != 0;
        }
        return (cached & 2ULL) != 0;
    }
    MemoryInfo info{};
    u32 pageInfo = 0;
    bool readable = false;
    bool isNativeHeap = false;
    if (!R_FAILED(svcQueryMemory(&info, &pageInfo, static_cast<u64>(address)))) {
        readable = (info.perm & Perm_R) != 0;
        if ((info.perm & Perm_Rw) == Perm_Rw && page >= info.addr &&
            info.size >= 0x1000ULL && page - info.addr <= info.size - 0x1000ULL) {
            if (envHasHeapOverride()) {
                const uintptr_t heap =
                    reinterpret_cast<uintptr_t>(envGetHeapOverrideAddr());
                const uint64_t heapSize = envGetHeapOverrideSize();
                isNativeHeap = heap != 0 && page >= heap &&
                               heapSize >= 0x1000ULL &&
                               page - heap <= heapSize - 0x1000ULL;
            } else {
                isNativeHeap = (info.type & MemState_Type) == MemType_Heap;
            }
        }
    }
    __atomic_store_n(&g_probePages[slot],
                     (pageId << 3) | (isNativeHeap ? 4ULL : 0ULL) |
                         (readable ? 2ULL : 0ULL) | 1ULL,
                     __ATOMIC_RELAXED);
    if (isNativeHeapOut != nullptr) {
        *isNativeHeapOut = isNativeHeap;
    }
    return readable;
}

bool probeKernelReadable(uintptr_t address) {
    return probeKernelPageInfo(address, nullptr);
}

// THE READ. One field, one verdict, one reason.
ProbeValue probeReadGuest(uintptr_t bias, uintptr_t address, unsigned bytes) {
    ProbeValue out{};
    if (address == 0) {
        out.reason = "null";
        return out;
    }
    if (bytes != 1 && bytes != 4 && bytes != 8) {
        out.reason = "align";
        return out;
    }
    if ((address & (bytes - 1u)) != 0u) {
        out.reason = "align";
        return out;
    }
    if (guestImageContains(address, bytes)) {
        // The loader's own PT_LOAD table. Exact, and free.
        out.map = ProbeMap::kImage;
    } else {
        if (bias == 0) {
            out.reason = "no-bias";
            return out;
        }
        // Accept addresses inside the guest window OR in the native process
        // heap (hbloader override on NRO, MemType_Heap on standalone NSP where
        // ASLR can place AliasCode >100 GiB above the process heap).
        const uintptr_t lo =
            bias > kGuestWindowRadius ? static_cast<uintptr_t>(bias - kGuestWindowRadius) : 0;
        const uintptr_t hi =
            static_cast<uintptr_t>(bias + kGuestWindowRadius);
        const bool inWindow = (address >= lo && address < hi);
        bool isNativeHeap = false;
        const bool readable = probeKernelPageInfo(address, &isNativeHeap);
        if (!inWindow && !isNativeHeap) {
            out.reason = "outside-guest";
            return out;
        }
        if (!readable) {
            out.reason = "unmapped";
            return out;
        }
        out.map = ProbeMap::kKernel;
    }
    // The double read. Both halves are volatile loads of the same address
    // with a compiler barrier between them, so the compiler may not merge
    // them and may not move the second before the first. A concurrent
    // writer in the guest is what this catches.
    uint64_t first = 0;
    uint64_t second = 0;
    if (bytes == 1) {
        const volatile uint8_t* const p =
            reinterpret_cast<const volatile uint8_t*>(address);
        first = *p;
        __asm__ __volatile__("" ::: "memory");
        second = *p;
    } else if (bytes == 4) {
        const volatile uint32_t* const p =
            reinterpret_cast<const volatile uint32_t*>(address);
        first = *p;
        __asm__ __volatile__("" ::: "memory");
        second = *p;
    } else {
        const volatile uint64_t* const p =
            reinterpret_cast<const volatile uint64_t*>(address);
        first = *p;
        __asm__ __volatile__("" ::: "memory");
        second = *p;
    }
    if (first != second) {
        out.reason = "mismatch";
        return out;
    }
    out.value = first;
    out.ok = true;
    out.reason = "ok";
    return out;
}

// A field's value, or the REASON it has none. A number is never printed for
// a field that was not read, so "0" can only ever mean "read, and it was 0".
const char* probeText(const ProbeValue& value, char* buffer, size_t capacity,
                      bool hex) {
    if (value.ok) {
        if (hex) {
            __builtin_snprintf(buffer, capacity, "0x%llx",
                               (unsigned long long)value.value);
        } else {
            __builtin_snprintf(buffer, capacity, "%llu",
                               (unsigned long long)value.value);
        }
        return buffer;
    }
    __builtin_snprintf(buffer, capacity, "%s",
                       value.reason != nullptr ? value.reason : "unread");
    return buffer;
}

// A .bss cell reached through an R_AARCH64_RELATIVE GOT slot.
//
// After the loader has run, the slot holds loadBias + <addend>: a RUNTIME
// address of the cell. If the relocation was never applied the slot still
// holds the raw addend, which is an ELF VADDR -- and dereferencing that
// would read the host's memory at a low address, which is how a probe turns
// a measurement into a crash. Both forms are accepted and re-based here,
// and the form that was used is reported, so the line says WHICH address
// was read.
struct ProbeCell {
    uintptr_t address{};
    const char* form{"none"};
};

ProbeCell probeResolveCell(uintptr_t bias, uint64_t slotValue,
                            uint64_t expectElfVa) {
    ProbeCell out{};
    if (bias == 0 || slotValue == 0) {
        return out;
    }
    if (slotValue == expectElfVa) {
        out.address = static_cast<uintptr_t>(bias) + expectElfVa;
        out.form = "unrelocated";
        return out;
    }
    if (slotValue == static_cast<uint64_t>(bias) + expectElfVa) {
        out.address = static_cast<uintptr_t>(slotValue);
        out.form = "relocated";
        return out;
    }
    return out;   // an unknown shape is NOT dereferenced
}

// THE POSITIVE CONTROL. "EventMapScreen" lives in .rodata at 0x3fcc66 and
// its bytes are known from the file on disk, so reading it back and
// comparing is a proof that this probe's read path works -- without it,
// every other number on the line is unfalsifiable.
constexpr uint64_t kFeGateControlElfVa = 0x3FCC66ULL;
constexpr char kFeGateControlText[] = "EventMapScreen";

// 'ok' when the control was read back EXACTLY, 'fail' when it was read and
// did not match (which invalidates every other value on the line), and
// 'unread' when it could not be read at all.
//
// The COMPARISON with the expectation as an argument, so that the failure
// path can be EXERCISED rather than only asserted: a control that cannot
// fail would report "ok" for a probe that is reading garbage. The
// expected text is a parameter here, and the caller below is the one that
// knows where the real control lives.
const char* probeControlVerdictExpect(uintptr_t bias, uintptr_t address,
                                       const char* expect, size_t expectLen,
                                       char* buffer, size_t capacity) {
    if (bias == 0 || expect == nullptr || expectLen == 0) {
        __builtin_snprintf(buffer, capacity, "unread");
        return buffer;
    }
    for (size_t index = 0; index < expectLen; ++index) {
        const ProbeValue byte = probeReadGuest(bias, address + index, 1);
        if (!byte.ok) {
            __builtin_snprintf(buffer, capacity, "unread");
            return buffer;
        }
        if (byte.value != static_cast<uint64_t>(
                             static_cast<uint8_t>(expect[index]))) {
            __builtin_snprintf(buffer, capacity, "fail");
            return buffer;
        }
    }
    __builtin_snprintf(buffer, capacity, "ok");
    return buffer;
}

const char* probeControlVerdict(uintptr_t bias, char* buffer, size_t capacity) {
    return probeControlVerdictExpect(
        bias, static_cast<uintptr_t>(bias + kFeGateControlElfVa),
        kFeGateControlText, sizeof(kFeGateControlText), buffer, capacity);
}

// The menu-gate's two reads used to live here: menuGateReadWord() and
// menuGateReadByte(). They are GONE, and the probes below call the trusted
// primitive directly instead, because the primitive carries the reason a
// read failed and the wrappers could not.
//
// They also used to ask svcQueryMemory for EVERY address, including the
// ones inside the guest image where the loader's own PT_LOAD table is the
// exact answer, and they took ONE volatile load and reported it. Both are
// fixed by the primitive: the mapping test is the strongest one that
// applies, and the read is taken twice and the two halves must agree.
//
// The old helpers' one-page cache is gone with them. The primitive's cache
// holds eight pages and is flushed once per sample, so a page the guest
// freed between two samples cannot be reported as readable because it was
// readable last time.

// One reading of the gate. Every field carries its own "was it readable"
// flag, so a refused read is reported as UNKNOWN and never as a value: a
// "term 2 = 0" that really means "term 2 could not be read" is exactly the
// confusion this probe exists to remove.
//
// The fields are ProbeValue now, not a bool plus a number, because a bool
// plus a number cannot say WHY a read failed and cannot survive the change
// from "unreadable" to "readable and zero" without the filter below missing
// the transition.
struct MenuGateSample {
    ProbeValue loaderCell{};
    ProbeValue loader{};
    ProbeValue loaderVptr{};
    ProbeValue loaderSlot21{};
    ProbeValue cloudCell{};
    ProbeValue cloud{};
    ProbeValue cloudFlag4c1{};
    ProbeValue cloudWord280{};
};

// The guest's frame counter is published in g_guestFrameNumber, next to the
// sampler state, because the sampler thread is above this probe.

MenuGateSample sampleMenuGate(uint64_t bias) {
    MenuGateSample s{};
    if (bias == 0) {
        return s;
    }
    // TERM 1's chain: the GOT slot holds the .bss CELL, and the cell holds
    // the menu-loader object. Two levels, exactly as the gate does it.
    s.loaderCell = probeReadGuest(
        bias, static_cast<uintptr_t>(bias + kMenuGateLoaderGotElfVa), 8);
    const ProbeCell loaderCell = probeResolveCell(
        bias, s.loaderCell.value, kMenuGateLoaderCellElfVa);
    s.loader = probeReadGuest(bias, loaderCell.address, 8);
    s.loaderVptr = probeReadGuest(
        bias, static_cast<uintptr_t>(s.loader.ok ? s.loader.value : 0), 8);
    s.loaderSlot21 = probeReadGuest(
        bias,
        static_cast<uintptr_t>((s.loaderVptr.ok ? s.loaderVptr.value : 0) +
                               kMenuGateLoaderSlot21Off),
        8);
    // TERM 2's chain: the same shape, the Cloudcell cell and the object.
    s.cloudCell = probeReadGuest(
        bias, static_cast<uintptr_t>(bias + kMenuGateCloudGotElfVa), 8);
    const ProbeCell cloudCell = probeResolveCell(
        bias, s.cloudCell.value, kMenuGateCloudCellElfVa);
    s.cloud = probeReadGuest(bias, cloudCell.address, 8);
    s.cloudFlag4c1 = probeReadGuest(
        bias,
        static_cast<uintptr_t>((s.cloud.ok ? s.cloud.value : 0) +
                               kMenuGateCloudFlag4c1Off),
        1);
    s.cloudWord280 = probeReadGuest(
        bias,
        static_cast<uintptr_t>((s.cloud.ok ? s.cloud.value : 0) +
                               kMenuGateCloudWord280Off),
        8);
    return s;
}

// '1' the term is satisfied, '0' it is not, 'u' it could not be read.
//
// 'u', NOT '?'. A '?' in a log line is indistinguishable from a typo or a
// truncated field, and the old line used it for BOTH a term that was not
// readable and the overall gate verdict -- so "the gate could not be
// evaluated" and "the gate is closed" were the same token on the page.
char menuGateTerm(bool known, bool satisfied) {
    if (!known) {
        return 'u';
    }
    return satisfied ? '1' : '0';
}

// THE ONE LINE. All four terms, the two object pointers, the menu-loader's
// vtable address point, and the readability mask that says which of the
// reads behind the numbers actually happened.
//
// EVERY VALUE CARRIES ITS OWN OK FLAG NOW, including the ones that never
// had one. The old line printed `mlvtab=` and `mls21=` with no flag at all,
// and printed `t1=`/`t2=` with a flag that could not say WHY the read
// failed. A value that could not be read is printed as the REASON, never as
// a number.
void emitMenuGateSample(uint64_t frames, const char* carrier,
                         const MenuGateSample& s) {
    const bool t1Known = s.loader.ok;
    const bool t2Known = s.cloud.ok;
    const bool t3Known = s.cloudFlag4c1.ok;
    const bool t4Known = s.cloudWord280.ok;
    const bool t1 = t1Known && s.loader.value != 0;
    const bool t2 = t2Known && s.cloud.value != 0;
    const bool t3 = t3Known && s.cloudFlag4c1.value != 0;
    const bool t4 = t4Known && (s.cloudWord280.value & 1ULL) == 0ULL;
    const bool allKnown = t1Known && t2Known && t3Known && t4Known;
    const bool allSatisfied = t1 && t2 && t3 && t4;
    const char* gate = allKnown ? (allSatisfied ? "1" : "0") : "unknown";
    // The vtable's address point, as an ELF vaddr when it is inside the
    // image, so it can be compared with the disassembly.
    const uint64_t bias = static_cast<uint64_t>(resolveMainImageLoadBias());
    char vtabElfText[32] = "-";
    const char* vtabElf = vtabElfText;
    if (s.loaderVptr.ok && bias != 0 && s.loaderVptr.value >= bias &&
        s.loaderVptr.value - bias < 0x4000000ULL) {
        __builtin_snprintf(vtabElfText, sizeof(vtabElfText), "rr3+0x%llx",
                           (unsigned long long)(s.loaderVptr.value - bias));
    }
    unsigned mask = 0;
    mask |= s.loaderCell.ok ? 1u : 0u;
    mask |= s.loader.ok ? 2u : 0u;
    mask |= s.loaderVptr.ok ? 4u : 0u;
    mask |= s.cloudCell.ok ? 8u : 0u;
    mask |= s.cloud.ok ? 16u : 0u;
    mask |= s.cloudFlag4c1.ok ? 32u : 0u;
    mask |= s.cloudWord280.ok ? 64u : 0u;
    char t1Text[32];
    char t2Text[32];
    char t3Text[24];
    char t4Text[32];
    char mlvtabText[32];
    char mls21Text[32];
    char line[640];
    __builtin_snprintf(
        line, sizeof(line),
        "menu-gate: f=%llu via=%s t1=%s t1ok=%c t2=%s t2ok=%c"
        " t3=4c1=%s t3ok=%c t4=280=%s t4bit=%u t4ok=%c gate=%s"
        " mlvtab=%s mlvtabok=%c mlvtabElf=%s mls21=%s mls21ok=%c rd=0x%02x",
        (unsigned long long)frames,
        carrier != nullptr ? carrier : "unknown",
        probeText(s.loader, t1Text, sizeof(t1Text), true),
        menuGateTerm(t1Known, t1),
        probeText(s.cloud, t2Text, sizeof(t2Text), true),
        menuGateTerm(t2Known, t2),
        probeText(s.cloudFlag4c1, t3Text, sizeof(t3Text), false),
        menuGateTerm(t3Known, t3),
        probeText(s.cloudWord280, t4Text, sizeof(t4Text), true),
        (unsigned)(s.cloudWord280.value & 1ULL), menuGateTerm(t4Known, t4),
        gate,
        probeText(s.loaderVptr, mlvtabText, sizeof(mlvtabText), true),
        s.loaderVptr.ok ? '1' : '0', vtabElf,
        probeText(s.loaderSlot21, mls21Text, sizeof(mls21Text), true),
        s.loaderSlot21.ok ? '1' : '0', mask);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        line, 96, 0);
}


// ---------------------------------------------------------------------------
// THE FRONT-END GATE: guest 0xa679a0.
//
// WHAT THE GUEST ACTUALLY DOES, DISASSEMBLED. 0xa679a0 is the front-end
// entry and it is TAIL-CALLED from 0xa67468, 0xa67fcc, 0xa685c4 and
// 0xa81d20, so it is not a virtual function and no vtable says anything
// about it.
//
//   0xa679ac  adrp x19,#0x1f6d000
//   0xa679b0  ldr  x19,[x19,#0xc88]   ; GOT 0x1f6dc88 -> .bss 0x1fa1d00
//   0xa679b4  ldr  x8,[x19]           ; G = *(0x1fa1d00)
//   0xa679b8  ldr  w9,[x8,#0x47c]     ; GATE A input
//   0xa679bc  cmp  w9,#0x14           ; == 20 ?
//   0xa679c0  b.eq 0xa67a50           ; *** GATE A: bail
//   0xa679c4  add  x0,x8,#0x478
//   0xa679c8  mov  w1,#1
//   0xa679cc  bl   0x15340f4          ; *(G+0x478) = 1
//   0xa679fc  ldr  x8,[x8,#0x5d8]     ; GOT 0x1f6d5d8 -> .bss 0x1fb2688
//   0xa67a08  ldr  x8,[x8]            ; the SAME object as G
//   0xa67a0c  ldr  x0,[x8,#0x17f8]    ; the screen manager
//   0xa67a10  bl   0x14a7d5c          ; ScreenManager::Find("EventMapScreen")
//   0xa67a14  cbz  x0,#0xa67a50       ; *** GATE B: bail
//   0xa67a2c  bl   0x1e17c80          ; dynamic_cast<EventMapScreen*>
//   0xa67a30  cbz  x0,#0xa67a50       ; *** GATE C: bail
//   0xa67a3c  bl   0xdac364           ; EventMapScreen::Enter(1)
//   0xa67a50  ldp  x29,x30,[sp],#0x20
//   0xa67a58  ret                    ; ALL THREE GATES LAND HERE
//
// So the front end either enters EventMapScreen or does nothing at all, and
// "does nothing" is exactly what a run that never reaches the menu looks
// like from the outside.
//
// THE TWO CELLS HOLD THE SAME OBJECT. 0x1fa1d00 and 0x1fb2688 are two
// different .bss words that both hold G: the front-end entry reads the
// first, and the predicate (0x13833cc, through its helper 0x10ab9a8) and
// the loading watchdog (0xb05810) read the second. The probe reads BOTH and
// says whether they agree, because a line that reports one as 0 and the
// other as non-zero is reporting a broken read, not a broken guest.
//
// GATE B AND GATE C CANNOT BE READ FROM OUTSIDE. Both need a CALL INTO THE
// GUEST: 0x14a7d5c walks the screen manager's registry and 0x1e17c80 is
// __dynamic_cast. Calling guest code from the host sampler thread would run
// guest code on a thread the guest never created, against a guest that is
// mid-frame. The probe says "not-probed" instead of guessing.
// ---------------------------------------------------------------------------

// Every address below is an ELF VADDR. The runtime address is always
// bias + vaddr, and bias comes from resolveMainImageLoadBias(), never from
// a constant.
constexpr uint64_t kFeGateGameGotElfVa     = 0x1F6DC88ULL;  // -> .bss 0x1fa1d00
constexpr uint64_t kFeGateGameCellElfVa    = 0x1FA1D00ULL;
constexpr uint64_t kFeGateCGlobalGotElfVa  = 0x1F6D5D8ULL;  // -> .bss 0x1fb2688
constexpr uint64_t kFeGateCGlobalCellElfVa = 0x1FB2688ULL;
constexpr uint64_t kFeGateMgrCellElfVa     = 0x1F95CD8ULL;  // the manager's cell
constexpr uint64_t kFeGateMgrGotElfVa      = 0x1F6D840ULL;  // -> .bss 0x1f95cd8
constexpr uint64_t kFeGateState478Off      = 0x478ULL;
constexpr uint64_t kFeGateState47cOff      = 0x47CULL;
constexpr uint64_t kFeGateScreenMgrOff     = 0x17F8ULL;
constexpr uint64_t kFeGateMgrByte8Off      = 0x8ULL;
constexpr uint64_t kFeGateMgrWord0cOff     = 0xCUL;
// The SCREEN REGISTRY, and the EventMapScreen instance inside the manager.
//
// The registry is an intrusive red-black tree at "mgr+0xa0" whose ROOT pointer
// is stored at "mgr+0xa8" (the sentinel is embedded there too). A root of 0
// means the registry is EMPTY, and then ScreenManager::Find("EventMapScreen")
// (0x14a7d5c) returns NULL and the front-end entry bails at GATE B.
//
// The only thing that FILLS the registry is MainMenuManager::Init (0x14a1a14),
// which calls the vtable's slot 3 (0x14bfb0c) -- "RegisterAllScreens" -- and
// that in turn calls Register("EventMapScreen", mgr+0x2850). The manager's own
// constructor does NOT call it (0 "blr" in 0x14c6600, checked with a positive
// control). So "is the root non-zero" is exactly "was Init ever run on THIS
// manager".
constexpr uint64_t kFeGateRegistryRootOff = 0xA8ULL;
constexpr uint64_t kFeGateEventMapInstOff = 0x2850ULL;
// THE STATE THAT REGISTERS THE FRONT-END ACTION TABLE.
//
// MEASURED 2026-10-23 (ELF, archive-independent): the front-end entry
// 0xa679a0 is reached from FOUR tail-callers, and the one that sets the
// "front end is up" byte (.bss 0x1f9d461) is 0xa67fcc -- which is entry #45
// of a 317-entry {fn, ctx} action table at 0x1e78b70, dispatched by a
// RUNTIME LOCALIZED NAME (the name is not in the .so at all).
//
// The table is filled by 0xe1d8bc, and that function has exactly ONE call
// site, and it is GATED:
//
//   0xe3b618  ldr  w8, [x0, #0x5d0]
//   0xe3b61c  cmp  w8, #3
//   0xe3b620  b.ne #0xe3b630        ; state != 3 -> the table is NEVER filled
//   0xe3b628  bl  #0xe27304          ; -> 0xe1d8bc
//
// and the field advances 1 -> 2 -> 3 through the setter 0xe3bd64. So
// "the state is not 3" is the measurable form of "the front end can never
// start", and it is read here from the manager object.
constexpr uint64_t kFeGateState5d0Off = 0x5D0ULL;
// THE "FRONT END IS UP" FLAG. 0xa67fcc stores 1 into this .bss byte
// immediately before it tail-calls the front-end entry 0xa679a0, and 0xed4898
// reads it as a gate. So the byte answers "was the front end entered"
// without running any guest code from the host sampler thread.
constexpr uint64_t kFeGateFrontEndUpCellElfVa = 0x1F9D461ULL;
// The two values that SHUT a gate.
constexpr uint32_t kFeGateStateBlocked     = 20U;
constexpr uint32_t kFeGateMgrBlocked       = 5U;

struct FeGateSample {
    ProbeValue gSlot{};
    ProbeValue g{};
    ProbeValue g2Slot{};
    ProbeValue g2{};
    ProbeValue st478{};
    ProbeValue st47c{};
    ProbeValue mgr{};
    ProbeValue mgr8{};
    ProbeValue mgr0c{};
    ProbeValue screenMgr{};
    ProbeValue regRoot{};
    ProbeValue evInst{};
    ProbeValue frontEndUp{};
    ProbeValue mgrState{};
    ProbeValue scrState{};
    ProbeValue scrVptr{};
    ProbeValue regKey0{};
    ProbeValue regKey1{};
    bool gMatch{false};
    bool mgrCellMatch{false};
    const char* gForm{"none"};
    const char* g2Form{"none"};
    unsigned readable{0};
    unsigned total{13};
};

FeGateSample sampleFeGate(uintptr_t bias) {
    FeGateSample s{};
    if (bias == 0) {
        return s;
    }
    // The two cells. Each one is read through its GOT slot and then
    // resolved, so a line that reports a cell address also reports WHICH
    // form of the relocation it saw.
    s.gSlot = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kFeGateGameGotElfVa), 8);
    s.g2Slot = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kFeGateCGlobalGotElfVa), 8);
    const ProbeCell cell1 =
        probeResolveCell(bias, s.gSlot.value, kFeGateGameCellElfVa);
    const ProbeCell cell2 =
        probeResolveCell(bias, s.g2Slot.value, kFeGateCGlobalCellElfVa);
    s.gForm = cell1.form;
    s.g2Form = cell2.form;
    s.g = probeReadGuest(bias, cell1.address, 8);
    s.g2 = probeReadGuest(bias, cell2.address, 8);
    s.gMatch = s.g.ok && s.g2.ok && s.g.value == s.g2.value;

    const uint64_t g = s.g.ok ? s.g.value : 0;
    if (s.g.ok && g != 0) {
        s.st478 = probeReadGuest(bias,
            static_cast<uintptr_t>(g + kFeGateState478Off), 4);
        s.st47c = probeReadGuest(bias,
            static_cast<uintptr_t>(g + kFeGateState47cOff), 4);
        s.screenMgr = probeReadGuest(bias,
            static_cast<uintptr_t>(g + kFeGateScreenMgrOff), 8);
    } else {
        // The dependent fields report WHY they have no value: the reason G
        // itself could not be read, or "null" when G was read and was zero.
        const char* why = s.g.ok ? "null" : s.g.reason;
        s.st478.reason = why;
        s.st47c.reason = why;
        s.screenMgr.reason = why;
    }

    // THE REGISTRY AND THE SCREEN INSTANCE.
    //
    // Two reads that between them say whether GATE B can pass at all:
    //   regRoot == 0    -> the registry is EMPTY -> Find() returns NULL -> GATE B
    //   regRoot != 0    -> the registry HAS entries -> GATE B is open
    //   evInst's vptr   -> must be 0x1e6c558 (FrontEnd::EventMapScreen); the
    //                      dynamic_cast at GATE C is a DOWNCAST to a base and
    //                      there is no subclass, so it cannot fail.
    if (s.screenMgr.ok && s.screenMgr.value != 0) {
        s.regRoot = probeReadGuest(bias,
            static_cast<uintptr_t>(s.screenMgr.value + kFeGateRegistryRootOff), 8);
        s.evInst = probeReadGuest(bias,
            static_cast<uintptr_t>(s.screenMgr.value + kFeGateEventMapInstOff), 8);
        s.frontEndUp = probeReadGuest(bias,
            static_cast<uintptr_t>(bias + kFeGateFrontEndUpCellElfVa), 1);
        s.scrState = probeReadGuest(bias,
            static_cast<uintptr_t>(s.screenMgr.value + kFeGateState5d0Off), 4);
        // WHOSE SCREEN MANAGER IS IT, AND WHAT IS IN THE REGISTRY?
        //
        // GATE B calls Find("EventMapScreen") on the object at G+0x17f8. If
        // that object is NOT the MainMenuManager (vtable 0x1edd008), the
        // registry it searches is a different tree and the gate can never
        // pass. And the key bytes of the tree's first node say WHICH name
        // was actually registered.
        s.scrVptr = probeReadGuest(bias,
            static_cast<uintptr_t>(s.screenMgr.value), 8);
        if (s.regRoot.ok && s.regRoot.value != 0) {
            s.regKey0 = probeReadGuest(bias,
                static_cast<uintptr_t>(s.regRoot.value + 0x20), 8);
            s.regKey1 = probeReadGuest(bias,
                static_cast<uintptr_t>(s.regRoot.value + 0x28), 8);
        }
    } else {
        const char* why = s.screenMgr.ok ? "null" : s.screenMgr.reason;
        s.regRoot.reason = why;
        s.evInst.reason = why;
        s.scrState.reason = why;
        s.scrVptr.reason = why;
        s.regKey0.reason = why;
        s.regKey1.reason = why;
    }

    // The RookieChampionshipManager. The CELL is read directly, because that
    // is where the guest's own constructor (0x1382a74: `str x0,[x8]` with
    // x8 = the .bss cell 0x1f95cd8) publishes it -- and the GOT slot that
    // points at that cell is read too, so the two can be checked against
    // each other instead of one of them being taken on faith.
    s.mgr = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kFeGateMgrCellElfVa), 8);
    if (s.mgr.ok && s.mgr.value != 0) {
        s.mgrState = probeReadGuest(bias,
            static_cast<uintptr_t>(s.mgr.value + kFeGateState5d0Off), 4);
    } else {
        s.mgrState.reason = s.mgr.ok ? "null" : s.mgr.reason;
    }
    const ProbeValue mgrSlot = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kFeGateMgrGotElfVa), 8);
    const ProbeCell mgrResolved =
        probeResolveCell(bias, mgrSlot.value, kFeGateMgrCellElfVa);
    s.mgrCellMatch = mgrResolved.address ==
        static_cast<uintptr_t>(bias + kFeGateMgrCellElfVa);
    if (s.mgr.ok && s.mgr.value != 0) {
        s.mgr8 = probeReadGuest(bias,
            static_cast<uintptr_t>(s.mgr.value + kFeGateMgrByte8Off), 1);
        s.mgr0c = probeReadGuest(bias,
            static_cast<uintptr_t>(s.mgr.value + kFeGateMgrWord0cOff), 4);
    } else {
        const char* why = s.mgr.ok ? "null" : s.mgr.reason;
        s.mgr8.reason = why;
        s.mgr0c.reason = why;
    }

    s.readable = 0;
    if (s.g.ok) { ++s.readable; }
    if (s.g2.ok) { ++s.readable; }
    if (s.st478.ok) { ++s.readable; }
    if (s.st47c.ok) { ++s.readable; }
    if (s.mgr.ok) { ++s.readable; }
    if (s.mgr8.ok) { ++s.readable; }
    if (s.mgr0c.ok) { ++s.readable; }
    if (s.screenMgr.ok) { ++s.readable; }
    if (s.regRoot.ok) { ++s.readable; }
    if (s.evInst.ok) { ++s.readable; }
    if (s.frontEndUp.ok) { ++s.readable; }
    if (s.mgrState.ok) { ++s.readable; }
    if (s.scrState.ok) { ++s.readable; }
    if (s.scrVptr.ok) { ++s.readable; }
    if (s.regKey0.ok) { ++s.readable; }
    if (s.regKey1.ok) { ++s.readable; }
    return s;
}

// THE PREDICATE AT 0x13833cc, DERIVED FROM THREE READS INSTEAD OF CALLED.
//
//   0x13833d4  ldrb w8,[x0,#8]     ; mgr+8   must be NON-ZERO
//   0x13833dc  ldr  w8,[x0,#0xc]   ; mgr+0xc must be != 5
//   0x13833e8  bl   0x10ab9a8      ; returns G+0x478, or 0 when G is null
//   0x13833ec  ldr  w8,[x0,#4]     ; -> *(G+0x47c); must be != 20
//   0x1383404  mov  w0,#1          ; otherwise return 1
//
// The guest's own call is not made -- it is guest code, and this probe runs
// on a host thread -- but the predicate is three loads and two compares, so
// it is REPRODUCED here from three validated reads. The line says
// "pred13833cc_src=derived", because a derived value and a called one are
// not the same evidence and a reader must be able to tell them apart.
//
// (The helper 0x10ab9a8 was checked: it loads GOT 0x1f6d5d8, dereferences
// the cell 0x1fb2688 to get G, adds 0x478, and returns 0 when G is null.
// So the third term really is *(G+0x47c) -- the SAME field GATE A reads.)
const char* feGateDerivedPredicate(const FeGateSample& s, char* buffer,
                                   size_t capacity) {
    if (!s.mgr8.ok || !s.mgr0c.ok || !s.st47c.ok) {
        __builtin_snprintf(buffer, capacity, "not-probed");
        return buffer;
    }
    const bool open = s.mgr8.value != 0 &&
                      s.mgr0c.value != kFeGateMgrBlocked &&
                      s.st47c.value != kFeGateStateBlocked;
    __builtin_snprintf(buffer, capacity, "%s", open ? "1" : "0");
    return buffer;
}

// ONE LINE, and every field on it carries its own ok flag.
void emitFeGateSample(uint64_t frames, const char* carrier,
                      const FeGateSample& s, uint64_t elapsedMs) {
    char gText[32];
    char g2Text[32];
    char st478Text[24];
    char st47cText[24];
    char mgrText[32];
    char mgr8Text[24];
    char mgr0cText[24];
    char screenMgrText[32];
    char regRootText[32];
    char evInstText[32];
    char feUpText[16];
    char mgrStText[24];
    char scrStText[24];
    char scrVptrText[32];
    char regKeyText[64];
    char regKeyText2[64];
    char controlText[16];
    char predText[16];

    // GATE A's verdict. '-' means "could not be read", and st47cok says so
    // next to it; it is never a guess.
    char gateAText[8];
    if (!s.st47c.ok) {
        __builtin_snprintf(gateAText, sizeof(gateAText), "-");
    } else {
        __builtin_snprintf(gateAText, sizeof(gateAText), "%d",
                           s.st47c.value == kFeGateStateBlocked ? 1 : 0);
    }

    // The line carries about twenty guest-supplied strings of up to 63 bytes
    // each, so 768 bytes was not enough for the compiler to prove (and the
    // guest to see) the whole thing: it reported the truncation.
    char line[2048];
    __builtin_snprintf(
        line, sizeof(line),
        "fe-gate: f=%llu t=%llu via=%s g=%s gok=%c gsrc=%s g2=%s g2ok=%c"
        " gmatch=%c st478=%s st478ok=%c st47c=%s st47cok=%c gateA_bail=%s"
        " mgr=%s mgrok=%c mgrcellok=%c mgr8=%s mgr8ok=%c mgr0c=%s mgr0cok=%c"
        " screenmgr=%s screenmgr_ok=%c screen_find=not-probed"
        " regroot=%s regrootok=%c evinst=%s evinstok=%c feup=%s feupok=%c"
        " mgrst=%s mgrstok=%c scrst=%s scrstok=%c"
        " scrvptr=%s scrvptrok=%c regkey0=%s regkey0ok=%c regkey1=%s regkey1ok=%c"
        " pred13833cc=%s pred13833cc_src=derived readable=%u/%u ctrl=%s",
        (unsigned long long)frames,
        (unsigned long long)elapsedMs,
        carrier != nullptr ? carrier : "unknown",
        probeText(s.g, gText, sizeof(gText), true), s.g.ok ? '1' : '0',
        s.gForm,
        probeText(s.g2, g2Text, sizeof(g2Text), true), s.g2.ok ? '1' : '0',
        s.gMatch ? '1' : '0',
        probeText(s.st478, st478Text, sizeof(st478Text), false),
        s.st478.ok ? '1' : '0',
        probeText(s.st47c, st47cText, sizeof(st47cText), false),
        s.st47c.ok ? '1' : '0',
        gateAText,
        probeText(s.mgr, mgrText, sizeof(mgrText), true), s.mgr.ok ? '1' : '0',
        s.mgrCellMatch ? '1' : '0',
        probeText(s.mgr8, mgr8Text, sizeof(mgr8Text), false),
        s.mgr8.ok ? '1' : '0',
        probeText(s.mgr0c, mgr0cText, sizeof(mgr0cText), false),
        s.mgr0c.ok ? '1' : '0',
        probeText(s.screenMgr, screenMgrText, sizeof(screenMgrText), true),
        s.screenMgr.ok ? '1' : '0',
        probeText(s.regRoot, regRootText, sizeof(regRootText), true),
        s.regRoot.ok ? '1' : '0',
        probeText(s.evInst, evInstText, sizeof(evInstText), true),
        s.evInst.ok ? '1' : '0',
        probeText(s.frontEndUp, feUpText, sizeof(feUpText), false),
        s.frontEndUp.ok ? '1' : '0',
        probeText(s.mgrState, mgrStText, sizeof(mgrStText), false),
        s.mgrState.ok ? '1' : '0',
        probeText(s.scrState, scrStText, sizeof(scrStText), false),
        s.scrState.ok ? '1' : '0',
        probeText(s.scrVptr, scrVptrText, sizeof(scrVptrText), true),
        s.scrVptr.ok ? '1' : '0',
        probeText(s.regKey0, regKeyText, sizeof(regKeyText), true),
        s.regKey0.ok ? '1' : '0',
        probeText(s.regKey1, regKeyText2, sizeof(regKeyText2), true),
        s.regKey1.ok ? '1' : '0',
        feGateDerivedPredicate(s, predText, sizeof(predText)),
        s.readable, s.total,
        probeControlVerdict(resolveMainImageLoadBias(), controlText,
                             sizeof(controlText)));
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        line, 98, 0);
}

// ---------------------------------------------------------------------------
// THE STATE CARRIER: the object the front end's state machine hangs on.
//
// CORRECTION, and it is the whole point of this section.
//
// WHAT WAS WRONG. This section used to say that 9GuiScreen is a GLOBAL
// SINGLETON whose pointer lives in the .bss cell 0x1fc6e98, and the probe
// read its "+0x5d0" from there. That cell holds a cc::Cloudcell, not a
// screen, so the readings were a networking helper's fields wearing a
// screen's names. Three independent facts from the file on disk:
//
//   1. the cell's object has the vtable at 0x1f63b58 (measured at runtime);
//   2. that vtable's typeinfo slot (0x1f63b50) has an R_AARCH64_RELATIVE
//      relocation with addend 0x1f63d58 -- the typeinfo object;
//   3. that typeinfo's __name slot (0x1f63d60) relocates to 0x601a34, and
//      0x601a34 holds the string "N2cc9CloudcellE".
//
// And the guest's own code agrees: the state setter 0xe3bd64 does
//
//   0xe3bdac  adrp x8,#0x1f6d000
//   0xe3bdb0  ldr  x8,[x8,#0x5d0]   ; GOT 0x1f6d5d0 -> .bss 0x1fc6e98
//   0xe3bdb4  ldr  x0,[x8]          ; the Cloudcell
//   0xe3bdb8  ldr  x8,[x0]
//   0xe3bdbc  ldr  x8,[x8,#0x90]    ; Cloudcell vtable slot 18
//   0xe3bdc0  blr  x8
//
// i.e. the cell is the Cloudcell singleton and the state machine merely
// NOTIFIES it. The probe now reports it under the name "cloud*" and keeps
// the reading, because the log is evidence.
//
// WHAT IS RIGHT. The manager the front end uses is *(G+0x17f8), and its
// RTTI is N9FrontEnd215MainMenuManagerE (vtable 0x1edd008, typeinfo
// 0x1edd140): a MainMenuManager, whose bases are FrontEnd2::Manager,
// GuiEventListener and cc::IEventListener -- NOT a GuiScreen. So the
// "+0x5d0" the fe-gate line reads on the manager is the MANAGER's own
// field and says nothing about the state machine.
//
// The state machine belongs to the object the manager OWNS at manager+0x420:
//
//   0x14c0238  mov  w0,#0x5e0 ; bl operator_new
//   0x14c0244  bl  0xe1d374            ; the constructor
//   0x14c024c  str  x20,[x19,#0x420]   ; -> manager+0x420
//
// The constructor installs the vtable at 0x1e78928 (GOT 0x1f72098 holds
// 0x1e78918 and the ctor adds 0x10), whose typeinfo slot 0x1e78920
// relocates to 0x1e79f58, whose __name is "N9FrontEnd219MainMenuCheatScreenE".
// That vtable is the ONLY one in the image that carries the state machine:
// slot 21 is 0xe3b5e8 (reads [this+0x5d0] and, at 3, calls the fill) and
// slot 22 is 0xe3bd64 (the 1 -> 2 -> 3 setter). The probe therefore reads
// the state from *(manager+0x420) and says which class that object is, BY
// NAME, through the image's own RTTI.
//
// THE STATE FIELD, +0x5d0, and the whole state machine (disassembled):
//
//   0xe1d58c  str wzr,[x19,#0x5d0]    ; the constructor 0xe1d374 sets 0
//   0xe3bd64  (a vtable slot)         ; 1 -> 2 and 2 -> 3, and nothing else
//   0xe3b184  (a vtable slot)         ; 0 -> 1
//   0xe3b618  ldr w8,[x0,#0x5d0] ; cmp w8,#3 ; b.ne
//   0xe3b628  bl 0xe27304              ; so ONLY state 3 reaches the fill
//   0xe27828  bl 0xe1d8bc              ; ... which fills the action table
//   0xe278fc  mov w8,#4
//   0xe27910  str w8,[x19,#0x5d0]      ; and only then does the state become 4
//
// The fill (0xe27828) and the state-4 store (0xe27910) are in the SAME
// function and write the SAME object (x19), and the fill comes FIRST. So
// "state == 4" is exactly "the action table was filled", and the only way
// to reach state 3 is to run the 1->2->3 setter twice.
//
// THE ACTION TABLE. 317 entries of {fn, ctx}, 0x10 bytes each, at 0x1e78b70
// (.data.rel.ro). Every one of the 317 `fn` words carries an
// R_AARCH64_RELATIVE relocation and not one `ctx` word carries any, so this
// is a 16-byte-stride {code pointer, zero} table and NOT a vtable: a vtable
// would relocate every 8-byte word. The three entries this probe reports
// are the front end's own tail-callers:
//
//   entry  0  fn = 0xa685c4    b 0xa679a0        (the front-end entry)
//   entry 17  fn = 0xa67468    b 0xa679a0
//   entry 45  fn = 0xa67fcc    strb 1,[GOT 0x1f6e580 -> 0x1f9d461]
//                                b 0xa679a0
//
// The "front end was entered" byte at 0x1f9d461 is reached only through
// GOT 0x1f6e580 (the only relocation in the image with that addend), and
// 0xa67fcc writes through it immediately before it tail-calls the front-end
// entry. So entry 45 is the action that enters the front end.
//
// THE EVENT MAP SCREEN IS NOT THE CARRIER EITHER. The manager's embedded
// EventMapScreen lives at manager+0x2850, and the word stored there is the
// object's V PTR -- the object itself is the address, not the value. The
// proof is the register call:
//
//   0x14bfcd4  mov  w8,#0x2850
//   0x14bfcdc  add  x1,x19,x8        ; x1 = manager+0x2850 (the INSTANCE)
//   0x14bfce0  add  x2,x2,#0xc66     ; "EventMapScreen"
//   0x14bfce8  bl   0x14a6158        ; Register(name, instance)
//
// and the value at manager+0x2850 is 0x1e6c558, which is a vtable ADDRESS
// POINT: its typeinfo slot at 0x1e6c550 relocates to 0x1e6c850, whose
// __name is "N9FrontEnd214EventMapScreenE". EventMapScreen derives from
// 9GuiScreen (single base, at offset 0), so it IS a screen -- but its
// vtable does not carry the state machine, so it is not the carrier.
//
// THE TABLE AT +0x470 IS NOT A {fn,ctx} ARRAY. This is where the brief and
// the disassembly disagree, and the disassembly wins:
//
//   0xe1d9a0  ldr x23,[x19,#0x470]     ; the vector's END pointer
//   0xe1d9a4  ldr x8,[x19,#0x478]      ; the vector's CAPACITY pointer
//   0xe1d9ac  cmp x23,x8 ; b.hs       ; end >= cap -> grow
//   0xe1da94  str x9,[x19,#0x470]      ; end = end + 0x80, one element
//
// so +0x470 is an END pointer into a vector of 0x80-BYTE elements (the
// action index is at element+0x60 and the localized name at element+0x68),
// not a pointer to a 0x10-byte-stride {fn,ctx} array. The probe therefore
// reports the runtime pointer, a runtime element count DERIVED from the
// pointers, and the count of non-zero fn words in the IMAGE table -- and it
// labels which is which, because "the count" of two different tables are
// two different claims.
//
// THE NAME TABLE. 317 entries of 0x18 bytes at 0x1f9d6d8 (.bss): the
// localized action names. The entry is NOT a libc++ std::string; it is the
// game's own {size byte, inline characters, heap pointer}. From the
// initializer at 0xe19634 (entry 0 is "Debug Race Selector: ", 21
// characters, size byte 0x2a = 21 << 1) and the destructor at 0xe19578
// (`tbz w9,#0` skips the entry, otherwise `ldur x0,[x8,#-8]` frees the
// pointer at entry+0x10):
//
//   size byte, low bit CLEAR -> SHORT: length = byte >> 1, characters
//                               inline at entry+1
//   size byte, low bit SET   -> LONG : length = u64 at entry+8, characters
//                               behind the heap pointer at entry+0x10
//
// The brief had the two branches the other way round. The destructor is
// unambiguous: the low bit SET is the one that frees a pointer at +0x10.
// ---------------------------------------------------------------------------

// Every address below is an ELF VADDR. The runtime address is always
// bias + vaddr, and bias comes from resolveMainImageLoadBias(), never from
// a constant.
constexpr uint64_t kGuiScreenCellElfVa   = 0x1FC6E98ULL;
constexpr uint64_t kGuiScreenGotElfVa    = 0x1F6D5D0ULL;
constexpr uint64_t kGuiScreenState5d0Off = 0x5D0ULL;
constexpr uint64_t kGuiScreenFlag4c1Off  = 0x4C1ULL;
constexpr uint64_t kGuiScreenVecEndOff   = 0x470ULL;
constexpr uint64_t kGuiScreenVecCapOff   = 0x478ULL;
constexpr uint64_t kGuiScreenVecBeginOff = 0x480ULL;
// The runtime vector's element: 0x80 bytes, with the action index at +0x60
// and the localized name at +0x68 (0xe1da78 and 0xe1da88).
constexpr uint64_t kGuiScreenElemSize   = 0x80ULL;
constexpr uint64_t kGuiScreenElemFnOff  = 0x10ULL;
constexpr uint64_t kGuiScreenElemIdxOff = 0x60ULL;
constexpr uint64_t kGuiScreenActionTabElfVa = 0x1E78B70ULL;
constexpr uint64_t kGuiScreenActionStride  = 0x10ULL;
constexpr uint64_t kGuiScreenActionCount   = 317ULL;
constexpr uint64_t kGuiScreenNameTabElfVa   = 0x1F9D6D8ULL;
constexpr uint64_t kGuiScreenNameStride     = 0x18ULL;
constexpr uint64_t kGuiScreenFeUpCellElfVa  = 0x1F9D461ULL;
constexpr uint64_t kGuiScreenThunk0ElfVa    = 0xA685C4ULL;
constexpr uint64_t kGuiScreenThunk17ElfVa   = 0xA67468ULL;
constexpr uint64_t kGuiScreenThunk45ElfVa   = 0xA67FCCULL;
// THE STATE CARRIER: the object the manager OWNS at manager+0x420.
//
//   0x14c0238  mov  w0,#0x5e0 ; bl operator_new
//   0x14c0240  mov  x20,x0
//   0x14c0244  bl  0xe1d374            ; the constructor
//   0x14c024c  str  x20,[x19,#0x420]   ; -> manager+0x420
//
// The constructor installs the vtable at 0x1e78928 (GOT 0x1f72098 holds
// 0x1e78918 and the ctor adds 0x10), and THAT vtable is the only one in the
// image that carries the state machine: slot 21 is 0xe3b5e8 (reads
// [this+0x5d0] and, at 3, calls the fill) and slot 22 is 0xe3bd64 (the
// 1 -> 2 -> 3 setter).
constexpr uint64_t kGuiScreenStateObjOff    = 0x420ULL;
constexpr uint64_t kGuiScreenStateVtabElfVa = 0x1E78928ULL;
// THE RTTI CONTROL: a vtable whose class name is known from the FILE, so
// the resolver can be shown to work (and to fail) at runtime. The
// EventMapScreen vtable at 0x1e6c558 has typeinfo 0x1e6c850, whose __name
// slot relocates to 0x4d2d9a, which holds the string below.
constexpr uint64_t kGuiScreenRttiCtlVtabElfVa = 0x1E6C558ULL;
constexpr char kGuiScreenRttiCtlClass[] = "N9FrontEnd214EventMapScreenE";
// THE LONGEST NAME THE PROBE WILL PRINT. The name table's long form holds a
// u64 length, and the length is what the escape expansion multiplies by
// four, so the buffer is sized for the worst case and the length is capped
// to keep the line bounded.
constexpr unsigned kGuiScreenNameMaxChars = 63U;
constexpr unsigned kGuiScreenNameBufChars  = 256U;
// THE TWO CANDIDATE VTABLE ADDRESS POINTS, both reported, neither assumed.
//
//   0x1e78920: the typeinfo slot of the group whose address point is
//              0x1e78928.
//   0x1e78928: what the constructor 0xe1d374 actually installs (GOT
//              0x1f72098 holds 0x1e78918 and the ctor adds 0x10). Its
//              typeinfo slot (0x1e78920) relocates to 0x1e79f58, whose
//              __name is "N9FrontEnd219MainMenuCheatScreenE" -- so it is
//              NOT a 9GuiScreen vtable, and slot 21 of it (0xe3b5e8) and
//              slot 22 of it (0xe3bd64) are the state machine.
//
// The line reports the CLOUD object's vtable pointer's ELF vaddr AND which
// of the two it equals, so a reader can tell "the vtable is somewhere else"
// apart from "the object is not a screen at all". The answer for the
// cc::Cloudcell is the third one: neither.
constexpr uint64_t kGuiScreenVtabSlotElfVa = 0x1E78920ULL;
constexpr uint64_t kGuiScreenVtabCtorElfVa = 0x1E78928ULL;
// The inline characters of a SHORT name live in entry+1..entry+0x15, with
// the NUL at entry+0x16, so 21 is the most a short name can be.
constexpr unsigned kGuiScreenShortInlineMax = 21U;
// The image table scan is a 5 KB walk (317 x 16 bytes). It is refreshed
// every 32nd sample and the line says how old the number is, so it can
// never be mistaken for a per-sample reading.
constexpr unsigned kGuiScreenScanEvery = 32U;

// ---------------------------------------------------------------------------
// THE RTTI RESOLVER: a vptr -> the class name, read out of the guest image.
//
// A vptr points at a vtable ADDRESS POINT. The typeinfo pointer sits at
// (vptr - 8), the typeinfo's __name pointer sits at (typeinfo + 8) for every
// Itanium ABI flavour (__class_type_info, __si_class_type_info and
// __vmi_class_type_info all put __name second), and the name itself is a
// NUL-terminated mangled string in .rodata.
//
// The pointers inside the image are RELOCATED when the guest is loaded, so at
// runtime a typeinfo slot holds loadBias + <vaddr>. An unrelocated image
// would hold the bare vaddr instead, and BOTH forms are accepted: the
// second one is not a guess, it is the same reasoning probeResolveCell()
// already uses for the .bss cells, and a pointer that is neither form is
// refused rather than dereferenced.
//
// The image's last addressable byte is .bss + 0x32b79 = 0x1fc7a99, so a
// pointer that lands inside [0, 0x2000000) and outside the loaded window is
// an unrelocated vaddr; anything else is refused.
// ---------------------------------------------------------------------------
constexpr uint64_t kProbeImageVaddrMax = 0x2000000ULL;

bool probePointerToElfVa(uintptr_t bias, uint64_t value, uint64_t* outVa) {
    if (bias == 0 || value == 0 || outVa == nullptr) {
        return false;
    }
    const uint64_t base = static_cast<uint64_t>(bias);
    if (value >= base && value - base < kProbeImageVaddrMax) {
        *outVa = value - base;
        return true;
    }
    if (value < kProbeImageVaddrMax) {
        *outVa = value;
        return true;
    }
    return false;
}

// The class name of the object whose vptr is `vptr`, or the reason there is
// none. `why` ALWAYS gets a string, so the log can say what went wrong
// instead of printing an empty name that looks like a real answer.
bool probeRttiClassName(uintptr_t bias, uint64_t vptr, char* out, size_t capacity,
                         const char** why) {
    if (out != nullptr && capacity > 0) {
        out[0] = '\0';
    }
    if (why != nullptr) {
        *why = "none";
    }
    if (bias == 0) {
        if (why != nullptr) { *why = "no-bias"; }
        return false;
    }
    if (vptr == 0) {
        if (why != nullptr) { *why = "null-vptr"; }
        return false;
    }
    uint64_t vptrVa = 0;
    if (!probePointerToElfVa(bias, vptr, &vptrVa)) {
        if (why != nullptr) { *why = "vptr-outside"; }
        return false;
    }
    if (vptrVa < 8ULL) {
        if (why != nullptr) { *why = "vptr-low"; }
        return false;
    }
    const ProbeValue tiSlot =
        probeReadGuest(bias, static_cast<uintptr_t>(bias + vptrVa - 8ULL), 8);
    if (!tiSlot.ok) {
        if (why != nullptr) { *why = tiSlot.reason; }
        return false;
    }
    uint64_t tiVa = 0;
    if (!probePointerToElfVa(bias, tiSlot.value, &tiVa)) {
        if (why != nullptr) { *why = "typeinfo-outside"; }
        return false;
    }
    const ProbeValue nameSlot =
        probeReadGuest(bias, static_cast<uintptr_t>(bias + tiVa + 8ULL), 8);
    if (!nameSlot.ok) {
        if (why != nullptr) { *why = nameSlot.reason; }
        return false;
    }
    uint64_t nameVa = 0;
    if (!probePointerToElfVa(bias, nameSlot.value, &nameVa)) {
        if (why != nullptr) { *why = "name-outside"; }
        return false;
    }
    size_t written = 0;
    for (unsigned index = 0; index < 160U; ++index) {
        const ProbeValue ch =
            probeReadGuest(bias, static_cast<uintptr_t>(bias + nameVa + index), 1);
        if (!ch.ok) {
            if (why != nullptr) { *why = ch.reason; }
            return false;
        }
        const uint8_t c = static_cast<uint8_t>(ch.value);
        if (c == 0) {
            if (out != nullptr && capacity > 0) {
                out[written < capacity ? written : capacity - 1U] = '\0';
            }
            if (written == 0) {
                if (why != nullptr) { *why = "empty"; }
                return false;
            }
            return true;
        }
        // A MANGLED NAME IS PRINTABLE ASCII. Anything else means the chain
        // resolved to something that is not a typeinfo name, and saying so
        // is better than printing bytes that nobody can read.
        if (c < 0x20u || c >= 0x7Fu) {
            if (why != nullptr) { *why = "not-printable"; }
            return false;
        }
        if (out != nullptr && written + 1U < capacity) {
            out[written] = static_cast<char>(c);
        }
        ++written;
    }
    if (why != nullptr) { *why = "unterminated"; }
    return false;
}

// THE RTTI RESOLVER'S POSITIVE CONTROL.
//
// A resolver that cannot fail is not a resolver. The image contains a
// vtable whose class name is known from the FILE: the EventMapScreen
// vtable at 0x1e6c558, whose typeinfo is 0x1e6c850 and whose name string
// is "N9FrontEnd214EventMapScreenE". Running the resolver on that address
// proves, AT RUNTIME, that (a) the RTTI layout assumption holds, (b) the
// loader applied the RELATIVE relocations the chain depends on, and (c) the
// string is where the file says it is.
//
// It CAN fail: if the loader did not relocate, the chain ends in
// "typeinfo-outside" and the control says "fail" -- which invalidates every
// class name on the line, exactly like the read control does.
const char* probeRttiSelfTest(uintptr_t bias, char* buffer, size_t capacity) {
    if (bias == 0) {
        __builtin_snprintf(buffer, capacity, "unread");
        return buffer;
    }
    static uintptr_t s_bias = 0;
    static char s_verdict[16] = "unread";
    if (s_bias != bias) {
        s_bias = bias;
        char name[128];
        const char* why = "none";
        if (probeRttiClassName(bias,
                               static_cast<uint64_t>(bias +
                                   kGuiScreenRttiCtlVtabElfVa),
                               name, sizeof(name), &why)) {
            __builtin_snprintf(s_verdict, sizeof(s_verdict), "%s",
                std::strcmp(name, kGuiScreenRttiCtlClass) == 0 ? "ok"
                                                              : "mismatch");
        } else {
            __builtin_snprintf(s_verdict, sizeof(s_verdict), "fail");
        }
    }
    __builtin_snprintf(buffer, capacity, "%s", s_verdict);
    return buffer;
}

struct GuiScreenSample {
    // ---- THE CLOUDCELL: the object the OLD probe called "guiptr". It is
    // a cc::Cloudcell, and it is kept here (RENAMED) because the log is
    // evidence: the line has to show WHY the old reading was wrong.
    ProbeValue cloudGotSlot{};
    ProbeValue cloudGotCell{};
    ProbeValue cloudPtr{};
    ProbeValue cloudVptr{};
    ProbeValue cloudState{};
    ProbeValue cloud4c1{};
    ProbeValue cloudVecEnd{};
    ProbeValue cloudVecCap{};
    ProbeValue cloudVecBegin{};
    char cloudClass[128]{};
    const char* cloudClassSrc{"none"};
    // ---- THE MANAGER: *(G+0x17f8), a FrontEnd2::MainMenuManager.
    ProbeValue gameGotSlot{};
    ProbeValue gameCell{};
    ProbeValue game{};
    ProbeValue mgr{};
    // ---- THE EVENT MAP SCREEN: the manager's embedded member at +0x2850.
    // The word stored there is its V PTR, not the object itself.
    ProbeValue evVptr{};
    char evClass[128]{};
    const char* evClassSrc{"none"};
    // ---- THE STATE CARRIER: the object the manager owns at +0x420.
    ProbeValue stateObj{};
    ProbeValue stateVptr{};
    char stateClass[128]{};
    const char* stateClassSrc{"none"};
    ProbeValue state5d0{};
    ProbeValue state4c1{};
    ProbeValue stateVecEnd{};
    ProbeValue stateVecCap{};
    ProbeValue stateVecBegin{};
    unsigned stateRtn{0};
    const char* stateRtnSrc{"n/a"};
    bool stateRtnLastMatch{false};
    bool stateVptrIsCarrier{false};
    // ---- THE IMAGE ACTION TABLE (317 entries of 0x10 at 0x1e78b70).
    ProbeValue act0{};
    ProbeValue act17{};
    ProbeValue act45{};
    unsigned actNonZero{0};
    unsigned actAge{0};
    // ---- THE NAME OF ACTION 45, out of the runtime name table.
    ProbeValue nameByte{};
    ProbeValue nameLen{};
    bool nameOk{false};
    unsigned nameLenValue{0};
    char name[kGuiScreenNameBufChars]{};
    const char* nameSrc{"none"};
    const char* nameLenSrc{"none"};
    // ---- MISC.
    ProbeValue feup{};
    bool gotMatch{false};
    bool vptrIsSlot{false};
    bool vptrIsCtor{false};
    const char* gotForm{"none"};
    unsigned readable{0};
    unsigned total{26};
};

// THE NAME, printable-safe and bounded.
//
// A name that could not be read is NOT an empty name: nameOk carries the
// difference, and `src` carries the reason. Every character is a separate
// checked read, because a heap string can be unmapped while the guest
// rewrites it.
void guiScreenReadName(uintptr_t bias, uintptr_t entry, char* out,
                        size_t outCapacity, GuiScreenSample* s) {
    s->nameOk = false;
    s->nameLenValue = 0;
    s->nameSrc = "none";
    s->nameLenSrc = "none";
    out[0] = '\0';
    const ProbeValue flag = probeReadGuest(bias, entry, 1);
    if (!flag.ok) {
        s->nameSrc = flag.reason;
        return;
    }
    const uint8_t byte = static_cast<uint8_t>(flag.value);
    uintptr_t chars = 0;
    unsigned length = 0;
    if ((byte & 1u) != 0u) {
        // LONG: the length is a u64 at entry+8 and the characters are
        // behind the heap pointer at entry+0x10.
        s->nameSrc = "long";
        const ProbeValue len = probeReadGuest(bias, entry + 8, 8);
        const ProbeValue ptr = probeReadGuest(bias, entry + 0x10, 8);
        if (!len.ok) {
            s->nameSrc = len.reason;
            return;
        }
        if (!ptr.ok) {
            s->nameSrc = ptr.reason;
            return;
        }
        if (ptr.value == 0) {
            s->nameSrc = "null";
            return;
        }
        s->nameLen = len;
        s->nameLenSrc = "read";
        s->nameLenValue = len.value > kGuiScreenNameMaxChars
                              ? kGuiScreenNameMaxChars
                              : static_cast<unsigned>(len.value);
        if (len.value > kGuiScreenNameMaxChars) {
            // The length is reported CAPPED, and it says so, because a
            // truncated name that does not say it is truncated is a lie.
            s->nameLenSrc = "capped";
        }
        chars = static_cast<uintptr_t>(ptr.value);
        length = s->nameLenValue;
    } else {
        // SHORT: the length is the size byte shifted right by one, and the
        // characters are INLINE at entry+1. The length is DERIVED from the
        // byte that was read, which is why nameLenSrc says so.
        s->nameSrc = "short";
        length = static_cast<unsigned>(byte >> 1);
        if (length > kGuiScreenShortInlineMax) {
            s->nameSrc = "badlen";
            return;
        }
        s->nameLenSrc = "inline-derived";
        s->nameLenValue = length;
        chars = entry + 1;
    }
    // The READ loop covers the string's own length, not the output buffer:
    // an escaped byte takes four output characters, so capping the READ by
    // the buffer size would silently cut the tail off the name.
    unsigned written = 0;
    for (unsigned index = 0; index < length; ++index) {
        const ProbeValue ch = probeReadGuest(bias, chars + index, 1);
        if (!ch.ok) {
            out[written] = '\0';
            s->nameSrc = ch.reason;
            return;
        }
        const uint8_t c = static_cast<uint8_t>(ch.value);
        if (c == 0) {
            break;
        }
        if (c >= 0x20u && c < 0x7Fu) {
            if (written + 1U < outCapacity) {
                out[written++] = static_cast<char>(c);
            }
        } else {
            // ESCAPE, do not swallow. A byte outside 0x20..0x7e is printed
            // as \xNN, so the log stays readable AND the byte is still
            // visible. Printing '.' instead would have thrown the
            // information away, and a name is exactly the kind of thing
            // that has to survive into the log intact.
            if (written + 4U < outCapacity) {
                out[written++] = '\\';
                out[written++] = 'x';
                out[written++] = "0123456789abcdef"[(c >> 4) & 0x0Fu];
                out[written++] = "0123456789abcdef"[c & 0x0Fu];
            }
        }
    }
    out[written] = '\0';
    s->nameOk = true;
}

// The same reader, for a caller that does not want a sample object. The
// action-name dump needs one name at a time and keeps its own bookkeeping,
// and duplicating the long/short rules here would be a second copy of the
// one thing that must not drift.
bool guiScreenReadNameAt(uintptr_t bias, uintptr_t entry, char* out,
                         size_t outCapacity, unsigned* outLength,
                         const char** outSrc) {
    GuiScreenSample tmp{};
    guiScreenReadName(bias, entry, out, outCapacity, &tmp);
    if (outLength != nullptr) {
        *outLength = tmp.nameLenValue;
    }
    if (outSrc != nullptr) {
        *outSrc = tmp.nameSrc;
    }
    return tmp.nameOk;
}

// ONE READING OF THE CHAIN. Every field carries its own "was it
// readable" flag, so a refused read is reported as UNKNOWN and never as a
// value: "the state is 0" and "the state could not be read" are different
// observations and this line keeps them apart.
//
// THE CHAIN, and it is the chain the guest itself walks:
//
//   .bss 0x1fc6e98  -> the cc::Cloudcell           (the OLD "guiptr")
//   G               -> the game global
//   G+0x17f8        -> the FrontEnd2::MainMenuManager
//   manager+0x2850  -> the EventMapScreen's V PTR
//   manager+0x420   -> the state carrier's POINTER
GuiScreenSample sampleGuiScreen(uintptr_t bias) {
    GuiScreenSample s{};
    if (bias == 0) {
        // No image base. Every address below would be a bare ELF vaddr, and
        // reading one is how a probe turns a measurement into a crash, so
        // the line says WHY there is nothing instead of printing zeros.
        s.cloudGotSlot.reason = "no-bias";
        s.cloudGotCell.reason = "no-bias";
        s.cloudPtr.reason = "no-bias";
        s.cloudVptr.reason = "no-bias";
        s.cloudState.reason = "no-bias";
        s.cloud4c1.reason = "no-bias";
        s.cloudVecEnd.reason = "no-bias";
        s.cloudVecCap.reason = "no-bias";
        s.cloudVecBegin.reason = "no-bias";
        s.cloudClassSrc = "no-bias";
        s.gameGotSlot.reason = "no-bias";
        s.gameCell.reason = "no-bias";
        s.game.reason = "no-bias";
        s.mgr.reason = "no-bias";
        s.evVptr.reason = "no-bias";
        s.evClassSrc = "no-bias";
        s.stateObj.reason = "no-bias";
        s.stateVptr.reason = "no-bias";
        s.stateClassSrc = "no-bias";
        s.state5d0.reason = "no-bias";
        s.state4c1.reason = "no-bias";
        s.stateVecEnd.reason = "no-bias";
        s.stateVecCap.reason = "no-bias";
        s.stateVecBegin.reason = "no-bias";
        s.stateRtnSrc = "no-bias";
        s.feup.reason = "no-bias";
        s.act0.reason = "no-bias";
        s.act17.reason = "no-bias";
        s.act45.reason = "no-bias";
        s.nameByte.reason = "no-bias";
        s.nameLen.reason = "no-bias";
        s.nameSrc = "no-bias";
        s.nameLenSrc = "no-bias";
        return s;
    }
    // THE SINGLETON, through both routes the guest itself has, so the two
    // can be checked against each other instead of one being taken on
    // faith.
    // ---- THE CLOUDCELL, through both routes the guest itself has, so the
    // two can be checked against each other instead of one being taken on
    // faith. This is the object the OLD probe called the GuiScreen.
    s.cloudGotSlot = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kGuiScreenGotElfVa), 8);
    const ProbeCell gotCell = probeResolveCell(bias, s.cloudGotSlot.value,
                                                kGuiScreenCellElfVa);
    s.gotForm = gotCell.form;
    s.cloudGotCell = probeReadGuest(bias, gotCell.address, 8);
    s.cloudPtr = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kGuiScreenCellElfVa), 8);
    s.gotMatch = s.cloudPtr.ok && s.cloudGotCell.ok &&
                 s.cloudPtr.value == s.cloudGotCell.value;

    const uint64_t cloud = s.cloudPtr.ok ? s.cloudPtr.value : 0;
    if (s.cloudPtr.ok && cloud != 0) {
        s.cloudVptr = probeReadGuest(bias, static_cast<uintptr_t>(cloud), 8);
        s.cloudState = probeReadGuest(bias,
            static_cast<uintptr_t>(cloud + kGuiScreenState5d0Off), 4);
        s.cloud4c1 = probeReadGuest(bias,
            static_cast<uintptr_t>(cloud + kGuiScreenFlag4c1Off), 1);
        s.cloudVecEnd = probeReadGuest(bias,
            static_cast<uintptr_t>(cloud + kGuiScreenVecEndOff), 8);
        s.cloudVecCap = probeReadGuest(bias,
            static_cast<uintptr_t>(cloud + kGuiScreenVecCapOff), 8);
        s.cloudVecBegin = probeReadGuest(bias,
            static_cast<uintptr_t>(cloud + kGuiScreenVecBeginOff), 8);
        // The class name, so the log says WHY this object was rejected
        // instead of leaving the reader to guess.
        probeRttiClassName(bias, s.cloudVptr.ok ? s.cloudVptr.value : 0,
                           s.cloudClass, sizeof(s.cloudClass),
                           &s.cloudClassSrc);
    } else {
        // The dependent fields report WHY they have no value: the reason
        // the pointer itself could not be read, or "null" when it was read
        // and was zero.
        const char* why = s.cloudPtr.ok ? "null" : s.cloudPtr.reason;
        s.cloudVptr.reason = why;
        s.cloudState.reason = why;
        s.cloud4c1.reason = why;
        s.cloudVecEnd.reason = why;
        s.cloudVecCap.reason = why;
        s.cloudVecBegin.reason = why;
        s.cloudClassSrc = why;
    }
    if (s.cloudVptr.ok) {
        const uint64_t wantSlot =
            static_cast<uint64_t>(bias) + kGuiScreenVtabSlotElfVa;
        const uint64_t wantCtor =
            static_cast<uint64_t>(bias) + kGuiScreenVtabCtorElfVa;
        s.vptrIsSlot = s.cloudVptr.value == wantSlot;
        s.vptrIsCtor = s.cloudVptr.value == wantCtor;
    }
    // ---- THE MANAGER: G, then *(G+0x17f8). The front-end entry walks
    // exactly this chain (0xa679ac / 0xa679b4 / 0xa679dc).
    s.gameGotSlot = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kFeGateGameGotElfVa), 8);
    const ProbeCell gameCell = probeResolveCell(bias, s.gameGotSlot.value,
                                                 kFeGateGameCellElfVa);
    s.gameCell = probeReadGuest(bias, gameCell.address, 8);
    s.game = s.gameCell;
    if (s.game.ok && s.game.value != 0) {
        s.mgr = probeReadGuest(bias,
            static_cast<uintptr_t>(s.game.value + kFeGateScreenMgrOff), 8);
    } else {
        s.mgr.reason = s.game.ok ? "null" : s.game.reason;
    }
    // ---- THE EVENT MAP SCREEN (the manager's embedded member) and THE
    // STATE CARRIER (the object the manager owns).
    if (s.mgr.ok && s.mgr.value != 0) {
        s.evVptr = probeReadGuest(bias,
            static_cast<uintptr_t>(s.mgr.value + kFeGateEventMapInstOff), 8);
        s.stateObj = probeReadGuest(bias,
            static_cast<uintptr_t>(s.mgr.value + kGuiScreenStateObjOff), 8);
    } else {
        const char* why = s.mgr.ok ? "null" : s.mgr.reason;
        s.evVptr.reason = why;
        s.stateObj.reason = why;
    }
    if (s.evVptr.ok) {
        probeRttiClassName(bias, s.evVptr.value, s.evClass, sizeof(s.evClass),
                           &s.evClassSrc);
    } else {
        s.evClassSrc = s.evVptr.reason;
    }
    // ---- THE STATE CARRIER's own fields: +0x5d0 is the lifecycle state
    // (0 -> 1 -> 2 -> 3 -> 4), +0x4c1 is a precondition byte and +0x470 is
    // the END pointer of the vector the action names live in.
    if (s.stateObj.ok && s.stateObj.value != 0) {
        const uint64_t state = s.stateObj.value;
        s.stateVptr = probeReadGuest(bias, static_cast<uintptr_t>(state), 8);
        s.state5d0 = probeReadGuest(bias,
            static_cast<uintptr_t>(state + kGuiScreenState5d0Off), 4);
        s.state4c1 = probeReadGuest(bias,
            static_cast<uintptr_t>(state + kGuiScreenFlag4c1Off), 1);
        s.stateVecEnd = probeReadGuest(bias,
            static_cast<uintptr_t>(state + kGuiScreenVecEndOff), 8);
        s.stateVecCap = probeReadGuest(bias,
            static_cast<uintptr_t>(state + kGuiScreenVecCapOff), 8);
        s.stateVecBegin = probeReadGuest(bias,
            static_cast<uintptr_t>(state + kGuiScreenVecBeginOff), 8);
        probeRttiClassName(bias, s.stateVptr.ok ? s.stateVptr.value : 0,
                           s.stateClass, sizeof(s.stateClass),
                           &s.stateClassSrc);
        s.stateVptrIsCarrier =
            s.stateVptr.ok &&
            s.stateVptr.value ==
                static_cast<uint64_t>(bias) + kGuiScreenStateVtabElfVa;
    } else {
        const char* why = s.stateObj.ok ? "null" : s.stateObj.reason;
        s.stateVptr.reason = why;
        s.state5d0.reason = why;
        s.state4c1.reason = why;
        s.stateVecEnd.reason = why;
        s.stateVecCap.reason = why;
        s.stateVecBegin.reason = why;
        s.stateClassSrc = why;
    }
    // THE "FRONT END WAS ENTERED" BYTE. The same cell the fe-gate line
    // reads, read here too so this line stands on its own.
    s.feup = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kGuiScreenFeUpCellElfVa), 1);
    // THE IMAGE ACTION TABLE, entries 0, 17 and 45. These are the front
    // end's own tail-callers, so comparing them with the expected thunks
    // is a check on the IMAGE MAPPING and the relocations, not a guess.
    s.act45 = probeReadGuest(bias, static_cast<uintptr_t>(
        bias + kGuiScreenActionTabElfVa + 45ULL * kGuiScreenActionStride), 8);
    s.act17 = probeReadGuest(bias, static_cast<uintptr_t>(
        bias + kGuiScreenActionTabElfVa + 17ULL * kGuiScreenActionStride), 8);
    s.act0 = probeReadGuest(bias, static_cast<uintptr_t>(
        bias + kGuiScreenActionTabElfVa), 8);

    // THE RUNTIME VECTOR: the count is DERIVED from the pointers, not
    // scanned. The fill advances the end pointer by exactly one 0x80-byte
    // element per action (0xe1da94), so the count is (end - begin) / 0x80,
    // and it is reported only when that division is exact and lands in
    // range. Walking 317 heap elements instead would cost a page query
    // per element, and this probe runs 13 times a second.
    if (s.stateVecEnd.ok && s.stateVecBegin.ok && s.stateVecEnd.value != 0 &&
        s.stateVecBegin.value != 0) {
        if (s.stateVecEnd.value > s.stateVecBegin.value) {
            const uint64_t span = s.stateVecEnd.value - s.stateVecBegin.value;
            if (span % kGuiScreenElemSize != 0ULL) {
                s.stateRtnSrc = "noalign";
            } else {
                const uint64_t count = span / kGuiScreenElemSize;
                if (count < 1ULL || count > kGuiScreenActionCount) {
                    s.stateRtnSrc = "range";
                } else {
                    s.stateRtn = static_cast<unsigned>(count);
                    s.stateRtnSrc = "derived";
                    // CROSS-CHECK the LAST element: its index field must
                    // be count-1 and its fn must be the image table's entry
                    // count-1. If that holds, the 0x80-byte layout is
                    // confirmed at runtime and not just in the disassembly.
                    const uintptr_t last =
                        static_cast<uintptr_t>(s.stateVecEnd.value) -
                        kGuiScreenElemSize;
                    const ProbeValue idx = probeReadGuest(bias,
                        last + kGuiScreenElemIdxOff, 4);
                    const ProbeValue fn = probeReadGuest(bias,
                        last + kGuiScreenElemFnOff, 8);
                    const ProbeValue want = probeReadGuest(bias,
                        static_cast<uintptr_t>(bias + kGuiScreenActionTabElfVa +
                            (count - 1ULL) * kGuiScreenActionStride), 8);
                    s.stateRtnLastMatch = idx.ok && fn.ok && want.ok &&
                        idx.value + 1ULL == count && fn.value == want.value;
                }
            }
        } else {
            s.stateRtnSrc = "badspan";
        }
    } else {
        s.stateRtnSrc = s.stateVecEnd.ok ? "null" : s.stateVecEnd.reason;
    }

    // THE NAME OF ACTION 45, from the runtime name table.
    const uintptr_t nameEntry = static_cast<uintptr_t>(
        bias + kGuiScreenNameTabElfVa + 45ULL * kGuiScreenNameStride);
    s.nameByte = probeReadGuest(bias, nameEntry, 1);
    guiScreenReadName(bias, nameEntry, s.name, sizeof(s.name), &s);

    // THE IMAGE TABLE SCAN, RATE LIMITED. The table is in the image, so
    // its words are constant for a given bias: the count of non-zero fn
    // words is 317 when the loader applied the relocations and 0 when it
    // did not, and an unrelocated image is exactly the failure that would
    // otherwise be misread as "the table is empty". It does not need to be
    // redone 13 times a second.
    static unsigned s_scanTick = 0;
    static unsigned s_scanCount = 0;
    static unsigned s_scanAt = 0;
    static uintptr_t s_scanBias = 0;
    ++s_scanTick;
    if (s_scanBias != bias || (s_scanTick % kGuiScreenScanEvery) == 0U) {
        s_scanBias = bias;
        s_scanCount = 0;
        for (uint64_t index = 0; index < kGuiScreenActionCount; ++index) {
            const ProbeValue fn = probeReadGuest(bias, static_cast<uintptr_t>(
                bias + kGuiScreenActionTabElfVa +
                index * kGuiScreenActionStride), 8);
            if (fn.ok && fn.value != 0) {
                ++s_scanCount;
            }
        }
        s_scanAt = s_scanTick;
    }
    s.actNonZero = s_scanCount;
    s.actAge = s_scanTick - s_scanAt;

    s.readable = 0;
    if (s.cloudGotSlot.ok) { ++s.readable; }
    if (s.cloudGotCell.ok) { ++s.readable; }
    if (s.cloudPtr.ok) { ++s.readable; }
    if (s.cloudVptr.ok) { ++s.readable; }
    if (s.cloudState.ok) { ++s.readable; }
    if (s.cloud4c1.ok) { ++s.readable; }
    if (s.cloudVecEnd.ok) { ++s.readable; }
    if (s.cloudVecCap.ok) { ++s.readable; }
    if (s.cloudVecBegin.ok) { ++s.readable; }
    if (s.gameGotSlot.ok) { ++s.readable; }
    if (s.gameCell.ok) { ++s.readable; }
    if (s.mgr.ok) { ++s.readable; }
    if (s.evVptr.ok) { ++s.readable; }
    if (s.stateObj.ok) { ++s.readable; }
    if (s.stateVptr.ok) { ++s.readable; }
    if (s.state5d0.ok) { ++s.readable; }
    if (s.state4c1.ok) { ++s.readable; }
    if (s.stateVecEnd.ok) { ++s.readable; }
    if (s.stateVecCap.ok) { ++s.readable; }
    if (s.stateVecBegin.ok) { ++s.readable; }
    if (s.feup.ok) { ++s.readable; }
    if (s.act0.ok) { ++s.readable; }
    if (s.act17.ok) { ++s.readable; }
    if (s.act45.ok) { ++s.readable; }
    if (s.nameByte.ok) { ++s.readable; }
    return s;
}

// THE CONTROL'S FAILURE PATH, EXERCISED ONCE.
//
// probeControlVerdict() gates every line this file writes, so a control
// that could not fail would make the gate worthless: it would report "ok"
// for a probe that is reading garbage. This self-test runs the SAME
// comparison against a KNOWN-WRONG READ: the control text lives at
// bias+0x3fcc66, so bias+0x3fcc67 holds "ventMapScreen", and asking for
// "EventMapScreen" THERE must come out "fail". If it comes out "ok" the
// comparison is not comparing, and every verdict this file prints is
// worthless -- so the line says which of the two happened.
//
// The verdict is computed once per bias (the image cannot move while it is
// mapped) and costs 14 byte reads.
const char* guiScreenControlSelfTest(uintptr_t bias, char* buffer,
                                      size_t capacity) {
    if (bias == 0) {
        __builtin_snprintf(buffer, capacity, "unread");
        return buffer;
    }
    static uintptr_t s_bias = 0;
    static char s_verdict[16] = "unread";
    if (s_bias != bias) {
        s_bias = bias;
        char raw[16];
        probeControlVerdictExpect(bias,
            static_cast<uintptr_t>(bias + kFeGateControlElfVa + 1ULL),
            kFeGateControlText, sizeof(kFeGateControlText),
            raw, sizeof(raw));
        if (std::strcmp(raw, "fail") == 0) {
            __builtin_snprintf(s_verdict, sizeof(s_verdict), "fail-detected");
        } else if (std::strcmp(raw, "ok") == 0) {
            // The control said "ok" for a read that CANNOT be right. The
            // control is broken and every other number on the line is
            // unfalsifiable.
            __builtin_snprintf(s_verdict, sizeof(s_verdict), "not-failed");
        } else {
            __builtin_snprintf(s_verdict, sizeof(s_verdict), "%s", raw);
        }
    }
    __builtin_snprintf(buffer, capacity, "%s", s_verdict);
    return buffer;
}

// ONE LINE, and every field on it carries its own ok flag.
//
// THE FIELD NAMES ARE THE POINT OF THIS LINE. The old one called the
// cc::Cloudcell at .bss 0x1fc6e98 "guiptr", and a reader had no way to know
// that. So:
//   cloud*  -> the .bss 0x1fc6e98 object, a cc::Cloudcell (KEPT: evidence)
//   mgr     -> the FrontEnd2::MainMenuManager
//   ev*     -> the EventMapScreen embedded in the manager at +0x2850
//   gui*    -> the state carrier the manager owns at +0x420
//   act*    -> the IMAGE action table at 0x1e78b70 (not an object's field)
void emitGuiScreenSample(uint64_t frames, const char* carrier,
                          const GuiScreenSample& s, uint64_t elapsedMs) {
    const uint64_t bias = static_cast<uint64_t>(resolveMainImageLoadBias());
    char cloudCellText[32];
    char cloudText[32];
    char cloudVptrText[32];
    char cloudVptrElfText[32];
    char cloudStateText[24];
    char cloudFlagText[16];
    char cloudEndText[32];
    char cloudCapText[32];
    char cloudBeginText[32];
    char mgrText[32];
    char evVptrText[32];
    char stateObjText[32];
    char stateVptrText[32];
    char stateVptrElfText[32];
    char stateText[24];
    char flagText[16];
    char endText[32];
    char capText[32];
    char beginText[32];
    char feUpText[16];
    char act0Text[32];
    char act17Text[32];
    char act45Text[32];
    char controlText[16];
    char selfTestText[16];
    char rttiSelfText[16];

    // The vtable pointers as ELF vaddrs, so they can be compared with the
    // disassembly without the reader having to subtract the bias.
    __builtin_snprintf(cloudVptrElfText, sizeof(cloudVptrElfText), "-");
    if (s.cloudVptr.ok && bias != 0 && s.cloudVptr.value >= bias &&
        s.cloudVptr.value - bias < 0x4000000ULL) {
        __builtin_snprintf(cloudVptrElfText, sizeof(cloudVptrElfText),
            "rr3+0x%llx",
            (unsigned long long)(s.cloudVptr.value - bias));
    }
    __builtin_snprintf(stateVptrElfText, sizeof(stateVptrElfText), "-");
    if (s.stateVptr.ok && bias != 0 && s.stateVptr.value >= bias &&
        s.stateVptr.value - bias < 0x4000000ULL) {
        __builtin_snprintf(stateVptrElfText, sizeof(stateVptrElfText),
            "rr3+0x%llx",
            (unsigned long long)(s.stateVptr.value - bias));
    }
    const uint64_t want45 =
        static_cast<uint64_t>(bias) + kGuiScreenThunk45ElfVa;
    const uint64_t want17 =
        static_cast<uint64_t>(bias) + kGuiScreenThunk17ElfVa;
    const uint64_t want0 =
        static_cast<uint64_t>(bias) + kGuiScreenThunk0ElfVa;

    // The buffer is sized for the WHOLE line: the format alone is over a
    // thousand characters and the name field alone can carry 63, so a buffer
    // that only fits the format would truncate the tail -- and the tail is
    // where the control verdicts live.
    char line[4096];
    __builtin_snprintf(
        line, sizeof(line),
        "guiscreen: f=%llu t=%llu via=%s"
        " cloudptr=%s cloudptr_ok=%c cloudsrc=bss:0x1fc6e98"
        " cloudgot=%s cloudgot_ok=%c cloudgot_form=%s cloudgot_match=%c"
        " cloudvptr=%s cloudvptr_ok=%c cloudvptr_elf=%s"
        " cloudvptr_is_1e78920=%c cloudvptr_is_1e78928=%c"
        " cloudclass=%s cloudclass_src=%s"
        " cloudstate=%s cloudstate_ok=%c cloud4c1=%s cloud4c1_ok=%c"
        " cloudreg=%s cloudreg_ok=%c cloudregc=%s cloudregb=%s"
        " mgr=%s mgr_ok=%c"
        " evobj=mgr+0x2850 evvptr=%s evvptr_ok=%c evclass=%s evclass_src=%s"
        " guiobj=%s guiobj_ok=%c guisrc=mgr+0x420"
        " guivptr=%s guivptr_ok=%c guivptr_elf=%s guivptr_is_1e78928=%c"
        " guiclass=%s guiclass_src=%s"
        " guistate=%s guistate_ok=%c gui4c1=%s gui4c1_ok=%c"
        " guivec=%s guivec_ok=%c guivecc=%s guivecb=%s"
        " guirtn=%u guirtn_src=%s guirtlast_match=%c"
        " actn=%u actn_src=image:0x1e78b70 actn_age=%u"
        " act45=%s act45_ok=%c act45_is_a67fcc=%c"
        " act17=%s act17_ok=%c act17_is_a67468=%c"
        " act0=%s act0_ok=%c act0_is_a685c4=%c"
        " name45=\"%s\" name45_ok=%c name45_src=%s name45_len=%u"
        " name45_len_src=%s"
        " feup=%s feup_ok=%c readable=%u/%u ctrl=%s ctrl_selftest=%s"
        " rtti_selftest=%s",
        (unsigned long long)frames,
        (unsigned long long)elapsedMs,
        carrier != nullptr ? carrier : "unknown",
        probeText(s.cloudPtr, cloudText, sizeof(cloudText), true),
        s.cloudPtr.ok ? '1' : '0',
        probeText(s.cloudGotCell, cloudCellText, sizeof(cloudCellText), true),
        s.cloudGotCell.ok ? '1' : '0',
        s.gotForm,
        s.gotMatch ? '1' : '0',
        probeText(s.cloudVptr, cloudVptrText, sizeof(cloudVptrText), true),
        s.cloudVptr.ok ? '1' : '0',
        cloudVptrElfText,
        s.vptrIsSlot ? '1' : '0',
        s.vptrIsCtor ? '1' : '0',
        s.cloudClass,
        s.cloudClassSrc,
        probeText(s.cloudState, cloudStateText, sizeof(cloudStateText), false),
        s.cloudState.ok ? '1' : '0',
        probeText(s.cloud4c1, cloudFlagText, sizeof(cloudFlagText), false),
        s.cloud4c1.ok ? '1' : '0',
        probeText(s.cloudVecEnd, cloudEndText, sizeof(cloudEndText), true),
        s.cloudVecEnd.ok ? '1' : '0',
        probeText(s.cloudVecCap, cloudCapText, sizeof(cloudCapText), true),
        probeText(s.cloudVecBegin, cloudBeginText, sizeof(cloudBeginText), true),
        probeText(s.mgr, mgrText, sizeof(mgrText), true),
        s.mgr.ok ? '1' : '0',
        probeText(s.evVptr, evVptrText, sizeof(evVptrText), true),
        s.evVptr.ok ? '1' : '0',
        s.evClass,
        s.evClassSrc,
        probeText(s.stateObj, stateObjText, sizeof(stateObjText), true),
        s.stateObj.ok ? '1' : '0',
        probeText(s.stateVptr, stateVptrText, sizeof(stateVptrText), true),
        s.stateVptr.ok ? '1' : '0',
        stateVptrElfText,
        s.stateVptrIsCarrier ? '1' : '0',
        s.stateClass,
        s.stateClassSrc,
        probeText(s.state5d0, stateText, sizeof(stateText), false),
        s.state5d0.ok ? '1' : '0',
        probeText(s.state4c1, flagText, sizeof(flagText), false),
        s.state4c1.ok ? '1' : '0',
        probeText(s.stateVecEnd, endText, sizeof(endText), true),
        s.stateVecEnd.ok ? '1' : '0',
        probeText(s.stateVecCap, capText, sizeof(capText), true),
        probeText(s.stateVecBegin, beginText, sizeof(beginText), true),
        s.stateRtn, s.stateRtnSrc,
        s.stateRtnLastMatch ? '1' : '0',
        s.actNonZero, s.actAge,
        probeText(s.act45, act45Text, sizeof(act45Text), true),
        s.act45.ok ? '1' : '0',
        (s.act45.ok && s.act45.value == want45) ? '1' : '0',
        probeText(s.act17, act17Text, sizeof(act17Text), true),
        s.act17.ok ? '1' : '0',
        (s.act17.ok && s.act17.value == want17) ? '1' : '0',
        probeText(s.act0, act0Text, sizeof(act0Text), true),
        s.act0.ok ? '1' : '0',
        (s.act0.ok && s.act0.value == want0) ? '1' : '0',
        s.name,
        s.nameOk ? '1' : '0',
        s.nameSrc,
        s.nameLenValue,
        s.nameLenSrc,
        probeText(s.feup, feUpText, sizeof(feUpText), false),
        s.feup.ok ? '1' : '0',
        s.readable, s.total,
        probeControlVerdict(resolveMainImageLoadBias(), controlText,
                             sizeof(controlText)),
        guiScreenControlSelfTest(resolveMainImageLoadBias(), selfTestText,
                                  sizeof(selfTestText)),
        probeRttiSelfTest(resolveMainImageLoadBias(), rttiSelfText,
                          sizeof(rttiSelfText)));
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        line, 101, 0);
}

// The GuiScreen probe's own carrier: a CHANGE or a 1 s heartbeat, the same
// rule the other probes use, so a run in which nothing changes still says
// so once a second.
//
// The change test compares the READ FLAGS as well as the values: a field
// that went from "unreadable" to "readable, and the value happens to be 0"
// compares EQUAL on the value alone, and that is exactly the transition a
// reader is waiting for.
//
// The action-name dump lives below, next to the other emitters, and is
// declared here because the sampler calls it.
void emitActionNameDump(uintptr_t bias);

void sampleGuiScreenTerms(uint64_t frames, const char* carrier) {
    const uintptr_t bias = resolveMainImageLoadBias();
    const GuiScreenSample s = sampleGuiScreen(bias);
    // THE 317 NAMES, once per run. It is called from here rather than from
    // the sampler proper because it must not be able to run on EVERY tick:
    // the function itself refuses to do it twice for the same image load.
    emitActionNameDump(bias);
    if (carrier != nullptr && std::strcmp(carrier, "sampler") == 0) {
        struct Last {
            bool valid{};
            GuiScreenSample sample{};
            uint64_t tick{};
        };
        static Last s_last{};
        static unsigned s_lines = 0;
        static uint64_t s_firstTick = 0;
        constexpr unsigned kMaxLines = 200;
        if (s_lines >= kMaxLines) {
            return;
        }
        const uint64_t now = armGetSystemTick();
        const uint64_t freq = armGetSystemTickFreq();
        const uint64_t elapsedMs = (now - s_last.tick) * 1000ULL /
                                   (freq != 0 ? freq : 1);
        const bool heartbeatDue = s_last.valid && elapsedMs >= 1000ULL;
        const GuiScreenSample& p = s_last.sample;
        const bool changed =
            !s_last.valid ||
            p.cloudPtr.ok != s.cloudPtr.ok ||
            p.cloudPtr.value != s.cloudPtr.value ||
            p.cloudVptr.ok != s.cloudVptr.ok ||
            p.cloudVptr.value != s.cloudVptr.value ||
            p.cloudState.ok != s.cloudState.ok ||
            p.cloudState.value != s.cloudState.value ||
            p.cloud4c1.ok != s.cloud4c1.ok || p.cloud4c1.value != s.cloud4c1.value ||
            p.mgr.ok != s.mgr.ok || p.mgr.value != s.mgr.value ||
            p.evVptr.ok != s.evVptr.ok || p.evVptr.value != s.evVptr.value ||
            p.stateObj.ok != s.stateObj.ok ||
            p.stateObj.value != s.stateObj.value ||
            p.stateVptr.ok != s.stateVptr.ok ||
            p.stateVptr.value != s.stateVptr.value ||
            p.state5d0.ok != s.state5d0.ok ||
            p.state5d0.value != s.state5d0.value ||
            p.state4c1.ok != s.state4c1.ok ||
            p.state4c1.value != s.state4c1.value ||
            p.stateVecEnd.ok != s.stateVecEnd.ok ||
            p.stateVecEnd.value != s.stateVecEnd.value ||
            p.feup.ok != s.feup.ok || p.feup.value != s.feup.value ||
            p.act45.ok != s.act45.ok || p.act45.value != s.act45.value ||
            p.nameOk != s.nameOk || s.name[0] != p.name[0] ||
            p.stateRtn != s.stateRtn;
        if (!changed && !heartbeatDue) {
            return;
        }
        s_last.valid = true;
        s_last.sample = s;
        s_last.tick = now;
        if (s_firstTick == 0) {
            s_firstTick = now;
        }
        ++s_lines;
        emitGuiScreenSample(frames, carrier, s,
                            (now - s_firstTick) * 1000ULL /
                                (freq != 0 ? freq : 1));
        return;
    }
    emitGuiScreenSample(frames, carrier, s, 0);
}

// ---------------------------------------------------------------------------
// THE WHOLE NAME TABLE: all 317 action names, ONCE per run.
//
// THE TABLE. 317 entries of 0x18 bytes at 0x1f9d6d8, in .bss, so it exists
// only once the guest has built it -- there is nothing in the file to read.
// The fill 0xe1d8bc walks it with the same stride and the same count:
//
//   0xe1d8f4  adrp x21,#0x1f9d000 ; add x21,x21,#0x6d8
//   0xe1d934  add  x21,x21,#0x18
//   0xe1d938  cmp  x25,#0x13d          ; 0x13d = 317
//
// WHY IT IS RATE LIMITED. The dump is the only expensive thing this probe
// does: 317 entries, each a flag byte plus a character-by-character read of
// the name, and the long names live on the heap, so every one of those
// characters can miss the probe's eight-entry page cache and cost a kernel
// page query. It is therefore emitted ONCE per image load, with a small
// number of retries in case the first attempt landed before the guest had
// initialised the table.
//
// WHY A NAME PER LINE. The log is read with grep, and one name per line is
// the shape that greps best: "phase=action-name ... idx=45 name=...". The
// names are escaped (a byte outside 0x20..0x7e is printed as \xNN) so a
// name can never inject a control character into the log.
// ---------------------------------------------------------------------------
constexpr unsigned kActionNameDumpAttempts = 4U;
constexpr unsigned kActionNameDumpEvery = 256U;

void emitActionNameDump(uintptr_t bias) {
    if (bias == 0) {
        return;
    }
    static uintptr_t s_bias = 0;
    static unsigned s_attempts = 0;
    static unsigned s_tick = 0;
    static bool s_done = false;
    if (s_bias != bias) {
        s_bias = bias;
        s_attempts = 0;
        s_tick = 0;
        s_done = false;
    }
    if (s_done || s_attempts >= kActionNameDumpAttempts) {
        return;
    }
    ++s_tick;
    if (s_attempts > 0U && (s_tick % kActionNameDumpEvery) != 0U) {
        return;
    }
    // The table must be THERE before it is dumped: an all-empty dump would
    // read exactly like "the table holds 317 empty names".
    const uintptr_t entry0 = static_cast<uintptr_t>(
        bias + kGuiScreenNameTabElfVa);
    const ProbeValue flag = probeReadGuest(bias, entry0, 1);
    if (!flag.ok) {
        return;
    }
    const uint8_t byte = static_cast<uint8_t>(flag.value);
    if ((byte & 1u) != 0u) {
        // LONG: the characters are behind a heap pointer at entry+0x10.
        const ProbeValue ptr = probeReadGuest(bias, entry0 + 0x10, 8);
        if (!ptr.ok || ptr.value == 0) {
            return;
        }
    } else if ((byte >> 1) == 0u) {
        // SHORT and empty: the table has not been built yet.
        return;
    }
    ++s_attempts;
    char name[kGuiScreenNameBufChars];
    char details[kGuiScreenNameBufChars + 96U];
    unsigned named = 0;
    for (uint64_t index = 0; index < kGuiScreenActionCount; ++index) {
        const uintptr_t entry = static_cast<uintptr_t>(
            bias + kGuiScreenNameTabElfVa + index * kGuiScreenNameStride);
        unsigned length = 0;
        const char* src = "none";
        const bool ok = guiScreenReadNameAt(bias, entry, name, sizeof(name),
                                            &length, &src);
        if (ok && length > 0U) {
            ++named;
        }
        __builtin_snprintf(details, sizeof(details),
            "idx=%llu len=%u src=%s ok=%c name=\"%s\"",
            (unsigned long long)index, length,
            src != nullptr ? src : "none", ok ? '1' : '0', name);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "action-name", index, 0, details);
    }
    __builtin_snprintf(details, sizeof(details),
        "entries=%llu named=%u src=bss:0x1f9d6d8 stride=0x18 attempt=%u",
        (unsigned long long)kGuiScreenActionCount, named, s_attempts);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "action-names", kGuiScreenActionCount, 0, details);
    if (named > 0U) {
        s_done = true;
    }
}

// The front-end gate's own carrier: a CHANGE or a 1 s heartbeat, the same
// rule the other probes use, so a run in which nothing changes still says
// so once a second.
//
// The change test compares the READ FLAGS as well as the values. A field
// that went from "unreadable" to "readable, and the value happens to be 0"
// compares EQUAL on the value alone, and that is exactly the transition a
// reader is waiting for.
void sampleFeGateTerms(uint64_t frames, const char* carrier) {
    const uintptr_t bias = resolveMainImageLoadBias();
    if (bias == 0) {
        return;
    }
    const FeGateSample s = sampleFeGate(bias);
    if (carrier != nullptr && std::strcmp(carrier, "sampler") == 0) {
        struct Last {
            bool valid{};
            FeGateSample sample{};
            uint64_t tick{};
        };
        static Last s_last{};
        static unsigned s_lines = 0;
        static uint64_t s_firstTick = 0;
        constexpr unsigned kMaxLines = 200;
        if (s_lines >= kMaxLines) {
            return;
        }
        const uint64_t now = armGetSystemTick();
        const uint64_t freq = armGetSystemTickFreq();
        const uint64_t elapsedMs = (now - s_last.tick) * 1000ULL /
                                   (freq != 0 ? freq : 1);
        const bool heartbeatDue = s_last.valid && elapsedMs >= 1000ULL;
        const FeGateSample& p = s_last.sample;
        const bool changed =
            !s_last.valid ||
            p.g.ok != s.g.ok || p.g.value != s.g.value ||
            p.g2.ok != s.g2.ok || p.g2.value != s.g2.value ||
            p.st478.ok != s.st478.ok || p.st478.value != s.st478.value ||
            p.st47c.ok != s.st47c.ok || p.st47c.value != s.st47c.value ||
            p.mgr.ok != s.mgr.ok || p.mgr.value != s.mgr.value ||
            p.mgr8.ok != s.mgr8.ok || p.mgr8.value != s.mgr8.value ||
            p.mgr0c.ok != s.mgr0c.ok || p.mgr0c.value != s.mgr0c.value ||
            p.screenMgr.ok != s.screenMgr.ok ||
            p.screenMgr.value != s.screenMgr.value;
        if (!changed && !heartbeatDue) {
            return;
        }
        s_last.valid = true;
        s_last.sample = s;
        s_last.tick = now;
        if (s_firstTick == 0) {
            s_firstTick = now;
        }
        ++s_lines;
        emitFeGateSample(frames, carrier, s,
                         (now - s_firstTick) * 1000ULL / (freq != 0 ? freq : 1));
        return;
    }
    emitFeGateSample(frames, carrier, s, 0);
}

// ---------------------------------------------------------------------------
// THE LOADING STATE: the triple the guest itself prints.
//
// "Slow loading detected: [%d, %d, %d]" (format string 0x4051ed) is printed
// at 0xb058b8, from the function at 0xb05810:
//
//   0xb05850  mov  x19,x0           ; x19 = the object's base
//   0xb05854  add  x28,x0,x9        ; x9 = 0x10378, so x28 = x19 + 0x10378
//   0xb05888  ldr  w22,[x19,#0x1b38]; ARGUMENT 1: the LOAD_STATE enum
//   0xb05890  ldr  w23,[x28,#0x900] ; ARGUMENT 2: *(x19 + 0x10378 + 0x900)
//   0xb05878  adrp x8,#0x1f6d000
//   0xb0587c  ldr  x8,[x8,#0x5d8]   ; the SAME global chain as the front end
//   0xb0588c  ldr  x8,[x8]          ; G
//   0xb05898  ldr  x8,[x8,x9]       ; x9 = 0x113a0 -> *(G + 0x113a0)
//   0xb0589c  cbz  x8,#0xb058b0     ; null -> argument 3 is -1
//   0xb058a4  bl   0x991c8c         ; otherwise argument 3 = 0x991c8c(x+8)
//   0xb058b0  mov  w3,#-1
//   0xb058bc  mov  w1,w22 ; mov w2,w23 ; bl 0x10a0034
//
// x19 IS G. The chain is closed by the caller: 0x13b713c loads GOT
// 0x1f6d5d8 into x24, 0x13b7230 does `ldr x0,[x24]` -- that is G -- and
// passes it to 0x10afd44, which passes it to 0xb05810, which does
// `mov x19,x0`. So the state fields below are read off the SAME object the
// front-end gate reads.
//
// ARGUMENT 3 IS NOT CALLABLE FROM HERE. 0x991c8c is guest code that walks a
// container, so the probe reports the pointer the guest would call it with
// and says "not-probed" -- EXCEPT when that pointer is null, because then
// the guest's own branch (`cbz x8,#0xb058b0`) makes the value -1 with no
// call at all, and that one IS derivable.
//
// IT IS RATE-LIMITED, and the line says so: the guest only prints when at
// least 30 s have passed since the last one (0xb05848 reads the last stamp
// from .bss 0x1f97340, 0xb05870 compares (now-last)>>4 against 0x753 =
// 1875, i.e. 30000 ticks). So "the guest never printed" is a statement
// about the run, and the stamp below is what makes it checkable.
//
// NOTE ON THE SECOND ARGUMENT'S OFFSET. It is *(x19 + 0x10c78), because
// x28 = x19 + 0x10378 (the guest builds 0x10378 with `mov w9,#0x378` and
// `movk w9,#1,lsl#16`) and the load adds 0x900. An earlier note in this
// project put this field at x19 + 0x138100; that is a different offset and
// it is not the one the guest reads.
// ---------------------------------------------------------------------------

constexpr uint64_t kLoadState1ElfVa        = 0x1B38ULL;
constexpr uint64_t kLoadState2ElfVa        = 0x10C78ULL;
constexpr uint64_t kLoadState3ElfVa        = 0x113A0ULL;
constexpr uint64_t kLoadWatchdogStampElfVa = 0x1F97340ULL;

struct LoadStateSample {
    ProbeValue x19{};
    ProbeValue ls1{};
    ProbeValue ls2{};
    ProbeValue ls3p{};
    ProbeValue ls3{};
    ProbeValue stamp{};
    const char* ls3Src{"not-probed"};
    unsigned readable{0};
    unsigned total{4};
};

LoadStateSample sampleLoadState(uintptr_t bias) {
    LoadStateSample s{};
    if (bias == 0) {
        return s;
    }
    // The same global chain the guest's own watchdog uses.
    const ProbeValue slot = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kFeGateCGlobalGotElfVa), 8);
    const ProbeCell cell =
        probeResolveCell(bias, slot.value, kFeGateCGlobalCellElfVa);
    s.x19 = probeReadGuest(bias, cell.address, 8);
    const uint64_t x19 = s.x19.ok ? s.x19.value : 0;
    if (s.x19.ok && x19 != 0) {
        s.ls1 = probeReadGuest(bias,
            static_cast<uintptr_t>(x19 + kLoadState1ElfVa), 4);
        s.ls2 = probeReadGuest(bias,
            static_cast<uintptr_t>(x19 + kLoadState2ElfVa), 4);
        s.ls3p = probeReadGuest(bias,
            static_cast<uintptr_t>(x19 + kLoadState3ElfVa), 8);
    } else {
        const char* why = s.x19.ok ? "null" : s.x19.reason;
        s.ls1.reason = why;
        s.ls2.reason = why;
        s.ls3p.reason = why;
    }
    // The third argument. A null pointer makes the guest take its own
    // `mov w3,#-1` branch with no call, so -1 is derived, not guessed. A
    // non-null pointer needs 0x991c8c, which is guest code, so it is not
    // probed at all.
    if (s.ls3p.ok) {
        if (s.ls3p.value == 0) {
            s.ls3.ok = true;
            s.ls3.value = static_cast<uint64_t>(static_cast<int64_t>(-1));
            s.ls3.reason = "ok";
            s.ls3Src = "guest-null-branch";
        } else {
            s.ls3.reason = "not-probed";
            s.ls3Src = "guest-call-not-probed";
        }
    } else {
        s.ls3.reason = "not-probed";
        s.ls3Src = "guest-call-not-probed";
    }
    // The watchdog's own "last print" stamp, so "the guest never printed"
    // is checkable rather than assumed.
    s.stamp = probeReadGuest(bias,
        static_cast<uintptr_t>(bias + kLoadWatchdogStampElfVa), 8);

    s.readable = 0;
    if (s.ls1.ok) { ++s.readable; }
    if (s.ls2.ok) { ++s.readable; }
    if (s.ls3.ok) { ++s.readable; }
    if (s.ls3p.ok) { ++s.readable; }
    return s;
}

void emitLoadStateSample(uint64_t frames, const char* carrier,
                         const LoadStateSample& s, uint64_t elapsedMs) {
    char x19Text[32];
    char ls1Text[24];
    char ls2Text[24];
    char ls3Text[24];
    char ls3pText[32];
    char stampText[32];
    char controlText[16];

    // The third argument is a SIGNED int in the guest's own printf, so it is
    // printed signed: the guest's null branch makes it -1, and "18446744
    // 073709551615" would be a different number from the one the guest
    // prints.
    if (s.ls3.ok) {
        __builtin_snprintf(ls3Text, sizeof(ls3Text), "%d",
                           static_cast<int32_t>(s.ls3.value));
    } else {
        __builtin_snprintf(ls3Text, sizeof(ls3Text), "%s", s.ls3.reason);
    }

    char line[560];
    __builtin_snprintf(
        line, sizeof(line),
        "loadstate: f=%llu t=%llu via=%s x19=%s x19ok=%c"
        " x19src=global:got+0x1f6d5d8->bss+0x1fb2688"
        " ls1=%s ls1ok=%c ls2=%s ls2ok=%c ls2off=0x10c78"
        " ls3=%s ls3ok=%c ls3src=%s ls3p=%s ls3pok=%c"
        " wdtstamp=%s wdtstampok=%c readable=%u/%u ctrl=%s",
        (unsigned long long)frames,
        (unsigned long long)elapsedMs,
        carrier != nullptr ? carrier : "unknown",
        probeText(s.x19, x19Text, sizeof(x19Text), true), s.x19.ok ? '1' : '0',
        probeText(s.ls1, ls1Text, sizeof(ls1Text), false), s.ls1.ok ? '1' : '0',
        probeText(s.ls2, ls2Text, sizeof(ls2Text), false), s.ls2.ok ? '1' : '0',
        ls3Text, s.ls3.ok ? '1' : '0',
        s.ls3Src,
        probeText(s.ls3p, ls3pText, sizeof(ls3pText), true), s.ls3p.ok ? '1' : '0',
        probeText(s.stamp, stampText, sizeof(stampText), false),
        s.stamp.ok ? '1' : '0',
        s.readable, s.total,
        probeControlVerdict(resolveMainImageLoadBias(), controlText,
                             sizeof(controlText)));
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        line, 99, 0);
}

// The loading state's own carrier: a CHANGE or a 1 s heartbeat.
void sampleLoadStateTerms(uint64_t frames, const char* carrier) {
    const uintptr_t bias = resolveMainImageLoadBias();
    if (bias == 0) {
        return;
    }
    const LoadStateSample s = sampleLoadState(bias);
    if (carrier != nullptr && std::strcmp(carrier, "sampler") == 0) {
        struct Last {
            bool valid{};
            LoadStateSample sample{};
            uint64_t tick{};
        };
        static Last s_last{};
        static unsigned s_lines = 0;
        static uint64_t s_firstTick = 0;
        constexpr unsigned kMaxLines = 200;
        if (s_lines >= kMaxLines) {
            return;
        }
        const uint64_t now = armGetSystemTick();
        const uint64_t freq = armGetSystemTickFreq();
        const uint64_t elapsedMs = (now - s_last.tick) * 1000ULL /
                                   (freq != 0 ? freq : 1);
        const bool heartbeatDue = s_last.valid && elapsedMs >= 1000ULL;
        const LoadStateSample& p = s_last.sample;
        const bool changed =
            !s_last.valid ||
            p.x19.ok != s.x19.ok || p.x19.value != s.x19.value ||
            p.ls1.ok != s.ls1.ok || p.ls1.value != s.ls1.value ||
            p.ls2.ok != s.ls2.ok || p.ls2.value != s.ls2.value ||
            p.ls3p.ok != s.ls3p.ok || p.ls3p.value != s.ls3p.value ||
            p.ls3.ok != s.ls3.ok || p.ls3.value != s.ls3.value;
        if (!changed && !heartbeatDue) {
            return;
        }
        s_last.valid = true;
        s_last.sample = s;
        s_last.tick = now;
        if (s_firstTick == 0) {
            s_firstTick = now;
        }
        ++s_lines;
        emitLoadStateSample(frames, carrier, s,
                            (now - s_firstTick) * 1000ULL /
                                (freq != 0 ? freq : 1));
        return;
    }
    emitLoadStateSample(frames, carrier, s, 0);
}

// The guest's own 240-frame tick, plus a host-thread carrier.
//
// The frame-loop call is the one the project already has: `(frames % 240) ==
// 0`. It is ALSO the only one that can fire at all in a run whose frame loop
// stops around frame 120 -- it samples exactly once, at frame 0 -- so it
// cannot answer "which of the four terms is not satisfied" on its own. The
// host sampler thread (samplerWorker) keeps ticking after the frame loop is
// gone, and it is the carrier that turns this into a time series.
//
// The sampler emits on a CHANGE and on a 1 s heartbeat, the same rule the
// Cloudcell gate probe uses, so a run in which nothing changes still says
// so once a second.
void sampleMenuGateTerms(uint64_t frames, const char* carrier) {
    const uint64_t bias = static_cast<uint64_t>(resolveMainImageLoadBias());
    // ONE cache flush per sample, here, and not inside the four probes: the
    // probes share the page cache within a sample, so the guest's own object
    // page is asked about once instead of four times, and the flush still
    // bounds a stale "readable" answer to a single sample.
    probeFlushPageCache();
    // The MENU-ASSET gate, on the same carriers, sampled BEFORE the render
    // gate's own change filter: the two gates are independent, and a filter
    // that belongs to one of them must not silence the other.
    sampleMenuAssetGateTerms(frames, carrier);
    // The FRONT-END gate and the LOADING state, on the same carriers and
    // with the same change-or-heartbeat rule. They are sampled BEFORE the
    // render gate's filter for the same reason the menu-asset gate is: each
    // probe owns its own filter, so one probe's silence can never hide
    // another's change.
    sampleFeGateTerms(frames, carrier);
    // THE GUISCREEN SINGLETON, on the same carriers and with the same
    // change-or-heartbeat rule. It is the probe that reads the front end's
    // OWN lifecycle field (the 9GuiScreen singleton's +0x5d0), where the
    // fe-gate line above reads two other classes' fields at the same
    // offset -- which is why neither of them could say anything about the
    // front end.
    sampleGuiScreenTerms(frames, carrier);
    sampleLoadStateTerms(frames, carrier);
    const MenuGateSample s = sampleMenuGate(bias);
    if (carrier != nullptr && std::strcmp(carrier, "sampler") == 0) {
        struct Last {
            bool valid{};
            MenuGateSample sample{};
            uint64_t tick{};
        };
        static Last s_last{};
        static unsigned s_lines = 0;
        constexpr unsigned kMaxLines = 200;
        if (s_lines >= kMaxLines) {
            return;
        }
        const uint64_t now = armGetSystemTick();
        const uint64_t freq = armGetSystemTickFreq();
        const uint64_t elapsedMs = (now - s_last.tick) * 1000ULL /
                                   (freq != 0 ? freq : 1);
        const bool heartbeatDue = s_last.valid && elapsedMs >= 1000ULL;
        // The READ FLAGS are part of the comparison, not just the values.
        // The old filter compared values only, so a field that went from
        // "unreadable" to "readable, and the value is 0" compared EQUAL and
        // the probe stayed silent across exactly the transition a reader is
        // waiting for.
        const MenuGateSample& p = s_last.sample;
        const bool changed =
            !s_last.valid ||
            p.loaderCell.ok != s.loaderCell.ok ||
            p.loaderCell.value != s.loaderCell.value ||
            p.loader.ok != s.loader.ok || p.loader.value != s.loader.value ||
            p.loaderVptr.ok != s.loaderVptr.ok ||
            p.loaderVptr.value != s.loaderVptr.value ||
            p.cloudCell.ok != s.cloudCell.ok ||
            p.cloudCell.value != s.cloudCell.value ||
            p.cloud.ok != s.cloud.ok || p.cloud.value != s.cloud.value ||
            p.cloudFlag4c1.ok != s.cloudFlag4c1.ok ||
            p.cloudFlag4c1.value != s.cloudFlag4c1.value ||
            p.cloudWord280.ok != s.cloudWord280.ok ||
            p.cloudWord280.value != s.cloudWord280.value;
        if (!changed && !heartbeatDue) {
            return;
        }
        s_last.valid = true;
        s_last.sample = s;
        s_last.tick = now;
        ++s_lines;
    }
    emitMenuGateSample(frames, carrier, s);
}

// ---------------------------------------------------------------------------
// THE MENU-ASSET GATE: 0x13833cc, MEASURED.
//
// WHY A SECOND GATE. The gate measured above (0x12aefc0..0x12af010, the tail
// of the render entry) is OPEN: all four of its terms are satisfied from the
// moment the guest's own Cloudcell constructor finishes, and the guest calls
// the menu loader every frame. So the render path is not the blocker, and
// the menu-ASSET path is the one that has never been measured.
//
// THE GATE, DISASSEMBLED (guest 0x13833cc, a 68-byte function):
//
//   0x13833cc  stp  x29, x30, [sp, #-0x10]!
//   0x13833d0  mov  x29, sp
//   0x13833d4  ldrb w8, [x0, #8]      ; TERM 1: mgr+8   must be NON-ZERO
//   0x13833d8  cbz  w8, #0x13833f8    ;   -> return 0
//   0x13833dc  ldr  w8, [x0, #0xc]    ; TERM 2: mgr+0xc must be != 5
//   0x13833e0  cmp  w8, #5
//   0x13833e4  b.eq #0x13833f8        ;   -> return 0
//   0x13833e8  bl   #0x10ab9a8        ; CGlobal + 0x478 (or 0 if CGlobal is null)
//   0x13833ec  ldr  w8, [x0, #4]      ; TERM 3: CGlobal+0x47c must be != 20
//   0x13833f0  cmp  w8, #0x14
//   0x13833f4  b.ne #0x1383404        ;   -> return 1
//   0x13833f8  mov  w0, wzr            ; return 0
//   0x1383404  mov  w0, #1             ; return 1
//
// x0 IS THE MANAGER, and it arrives from the guest's own global chain:
//
//   0xdb8cb4  adrp x8, #0x1f6d000
//   0xdb8cb8  ldr  x8, [x8, #0x840]   ; the .bss CELL 0x1f95cd8
//   0xdb8cbc  ldr  x8, [x8]           ; the MANAGER object
//   0xdb8cc0  mov  x0, x8
//   0xdb8cc4  bl  #0x13833cc
//
// So the chain is the same TWO-LEVEL shape the render gate uses: the GOT slot
// holds the .bss cell, and the cell holds the object.
//
// THE CGlobal CHAIN is the one 0x13833e8 calls into (guest 0x10ab9a8):
//
//   0x10ab9a8  adrp x8, #0x1f6d000
//   0x10ab9ac  ldr  x8, [x8, #0x5d8]  ; the .bss CELL 0x1fb2688
//   0x10ab9b0  ldr  x8, [x8]          ; the CGlobal object
//   0x10ab9b4  add  x9, x8, #0x478
//   0x10ab9b8  cmp  x8, #0
//   0x10ab9bc  csel x0, xzr, x9, eq   ; CGlobal+0x478, or 0 when CGlobal is null
//
// and the gate then reads the word at +4 from that, i.e. CGlobal+0x47c.
//
// EVERY READ BELOW goes through the trusted primitive: the mapping test
// that applies (the loader's own PT_LOAD table inside the image, the
// kernel's page query outside it), and then a DOUBLE volatile load whose two
// halves must agree. A read that cannot be satisfied is reported as the
// REASON, never as a value: "term 2 = 0" and "term 2 could not be read"
// must never be the same observation.
//
// THE MANAGER'S CELL IS READ DIRECTLY as well as through its GOT slot.
// The guest's own constructor (0x1382a74: `adrp x8,#0x1f6d000; ldr
// x8,[x8,#0x840]; str x0,[x8]`) publishes the manager into the .bss cell
// 0x1f95cd8, and the GOT slot 0x1f6d840 is an R_AARCH64_RELATIVE
// relocation whose addend is that same cell -- so the two routes must agree,
// and the line says whether they did.
constexpr uint64_t kMenuAssetGateMgrGotElfVa = 0x1F6D840ULL;
constexpr uint64_t kMenuAssetGateCGlobalGotElfVa = 0x1F6D5D8ULL;
constexpr uint64_t kMenuAssetGateMgrCellElfVa = 0x1F95CD8ULL;
constexpr uint64_t kMenuAssetGateCGlobalCellElfVa = 0x1FB2688ULL;
constexpr uint64_t kMenuAssetGateMgrByte8Off = 0x8ULL;
constexpr uint64_t kMenuAssetGateMgrWord0cOff = 0xCULL;
constexpr uint64_t kMenuAssetGateCGlobalWord47cOff = 0x47CULL;
// The two values that SHUT the gate.
constexpr uint32_t kMenuAssetGateMgrBlockedValue = 5U;
constexpr uint32_t kMenuAssetGateCGlobalBlockedValue = 20U;

struct MenuAssetGateSample {
    ProbeValue mgrCell{};
    ProbeValue mgr{};
    ProbeValue byte8{};
    ProbeValue word0c{};
    ProbeValue cglobalCell{};
    ProbeValue cglobal{};
    ProbeValue word47c{};
};

MenuAssetGateSample sampleMenuAssetGate(uint64_t bias) {
    MenuAssetGateSample s{};
    if (bias == 0) {
        return s;
    }
    // The manager: the .bss CELL directly (that is where the guest's own
    // constructor publishes it), and the GOT slot that points at the cell,
    // so the two routes can be checked against each other.
    s.mgrCell = probeReadGuest(
        bias, static_cast<uintptr_t>(bias + kMenuAssetGateMgrCellElfVa), 8);
    const ProbeValue mgrSlot = probeReadGuest(
        bias, static_cast<uintptr_t>(bias + kMenuAssetGateMgrGotElfVa), 8);
    const ProbeCell mgrResolved = probeResolveCell(
        bias, mgrSlot.value, kMenuAssetGateMgrCellElfVa);
    s.mgr = probeReadGuest(bias, mgrResolved.address, 8);
    if (s.mgr.ok && s.mgr.value != 0) {
        s.byte8 = probeReadGuest(bias,
            static_cast<uintptr_t>(s.mgr.value + kMenuAssetGateMgrByte8Off), 1);
        s.word0c = probeReadGuest(bias,
            static_cast<uintptr_t>(s.mgr.value + kMenuAssetGateMgrWord0cOff), 4);
    } else {
        s.byte8.reason = "null";
        s.word0c.reason = "null";
    }
    // CGlobal: GOT slot -> .bss cell -> the CGlobal object.
    s.cglobalCell = probeReadGuest(
        bias, static_cast<uintptr_t>(bias + kMenuAssetGateCGlobalGotElfVa), 8);
    const ProbeCell cglobalResolved = probeResolveCell(
        bias, s.cglobalCell.value, kMenuAssetGateCGlobalCellElfVa);
    s.cglobal = probeReadGuest(bias, cglobalResolved.address, 8);
    if (s.cglobal.ok && s.cglobal.value != 0) {
        s.word47c = probeReadGuest(bias,
            static_cast<uintptr_t>(s.cglobal.value +
                                   kMenuAssetGateCGlobalWord47cOff),
            4);
    } else {
        s.word47c.reason = "null";
    }
    return s;
}

// ONE LINE: the manager pointer, mgr+8, mgr+0xc, CGlobal+0x47c, and whether
// the gate would return 1, with the guest's own frame number.
//
// EVERY VALUE CARRIES ITS OWN OK FLAG. The old line printed `mgr=` and
// `cg=` with NO flag at all, so "the manager pointer is 0" and "the manager
// pointer could not be read" were the same observation on the page -- and
// the manager pointer is the one field whose value contradicted the
// confirmed constructor call. A field that could not be read is now printed
// as the REASON.
void emitMenuAssetGateSample(uint64_t frames, const char* carrier,
                             const MenuAssetGateSample& s) {
    const bool t1Known = s.byte8.ok;
    const bool t2Known = s.word0c.ok;
    const bool t3Known = s.word47c.ok;
    const bool t1 = t1Known && s.byte8.value != 0;
    const bool t2 = t2Known && s.word0c.value != kMenuAssetGateMgrBlockedValue;
    const bool t3 = t3Known &&
                    s.word47c.value != kMenuAssetGateCGlobalBlockedValue;
    const bool allKnown = t1Known && t2Known && t3Known;
    const bool allSatisfied = t1 && t2 && t3;
    const char* gate = allKnown ? (allSatisfied ? "1" : "0") : "unknown";
    unsigned mask = 0;
    mask |= s.mgrCell.ok ? 1u : 0u;
    mask |= s.mgr.ok ? 2u : 0u;
    mask |= s.byte8.ok ? 4u : 0u;
    mask |= s.word0c.ok ? 8u : 0u;
    mask |= s.cglobalCell.ok ? 16u : 0u;
    mask |= s.cglobal.ok ? 32u : 0u;
    mask |= s.word47c.ok ? 64u : 0u;
    char mgrText[32];
    char m8Text[24];
    char m0cText[24];
    char cgText[32];
    char cg47cText[24];
    char line[512];
    __builtin_snprintf(
        line, sizeof(line),
        "masset-gate: f=%llu via=%s mgr=%s mgrok=%c m8=%s m8ok=%c m0c=%s"
        " m0cok=%c cg=%s cgok=%c cg47c=%s cg47cok=%c gate=%s rd=0x%02x",
        (unsigned long long)frames,
        carrier != nullptr ? carrier : "unknown",
        probeText(s.mgr, mgrText, sizeof(mgrText), true), s.mgr.ok ? '1' : '0',
        probeText(s.byte8, m8Text, sizeof(m8Text), false),
        menuGateTerm(t1Known, t1),
        probeText(s.word0c, m0cText, sizeof(m0cText), false),
        menuGateTerm(t2Known, t2),
        probeText(s.cglobal, cgText, sizeof(cgText), true),
        s.cglobal.ok ? '1' : '0',
        probeText(s.word47c, cg47cText, sizeof(cg47cText), false),
        menuGateTerm(t3Known, t3), gate, mask);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        line, 97, 0);
}

// The same change/heartbeat rule the render gate uses, so a run in which
// nothing changes still says so once a second.
//
// The READ FLAGS are part of the comparison, not just the values: the old
// filter compared values only, so the manager going from "unreadable" to
// "readable, and the value is 0" compared EQUAL and the probe stayed
// silent across exactly that transition.
void sampleMenuAssetGateTerms(uint64_t frames, const char* carrier) {
    const uint64_t bias = static_cast<uint64_t>(resolveMainImageLoadBias());
    const MenuAssetGateSample s = sampleMenuAssetGate(bias);
    if (carrier != nullptr && std::strcmp(carrier, "sampler") == 0) {
        struct Last {
            bool valid{};
            MenuAssetGateSample sample{};
            uint64_t tick{};
        };
        static Last s_last{};
        static unsigned s_lines = 0;
        constexpr unsigned kMaxLines = 200;
        if (s_lines >= kMaxLines) {
            return;
        }
        const uint64_t now = armGetSystemTick();
        const uint64_t freq = armGetSystemTickFreq();
        const uint64_t elapsedMs = (now - s_last.tick) * 1000ULL /
                                   (freq != 0 ? freq : 1);
        const bool heartbeatDue = s_last.valid && elapsedMs >= 1000ULL;
        const MenuAssetGateSample& p = s_last.sample;
        const bool changed =
            !s_last.valid ||
            p.mgrCell.ok != s.mgrCell.ok ||
            p.mgrCell.value != s.mgrCell.value ||
            p.mgr.ok != s.mgr.ok || p.mgr.value != s.mgr.value ||
            p.byte8.ok != s.byte8.ok || p.byte8.value != s.byte8.value ||
            p.word0c.ok != s.word0c.ok || p.word0c.value != s.word0c.value ||
            p.cglobalCell.ok != s.cglobalCell.ok ||
            p.cglobalCell.value != s.cglobalCell.value ||
            p.cglobal.ok != s.cglobal.ok || p.cglobal.value != s.cglobal.value ||
            p.word47c.ok != s.word47c.ok ||
            p.word47c.value != s.word47c.value;
        if (!changed && !heartbeatDue) {
            return;
        }
        s_last.valid = true;
        s_last.sample = s;
        s_last.tick = now;
        ++s_lines;
    }
    emitMenuAssetGateSample(frames, carrier, s);
}

// ---------------------------------------------------------------------------
// DIAGNOSTIC (STEP 1): force the guest's server-variable feature bits.
// ---------------------------------------------------------------------------
//
// THIS IS AN EXPERIMENT, NOT A FIX. It answers exactly one question:
//
//   Does the AssetDownloadService creation wait (guest 0x14048c8) depend on
//   the SERVER-VARIABLE FEATURE BITS, or on the Cloudcell SYNC itself?
//
// The guest keeps those bits in a bitmap of 64-bit words behind a pointer in
// .bss of the main image, at raw 0x1f9c290. The reader is guest 0xcfea60,
// disassembled here (not paraphrased):
//
//   0xcfea84  adrp x8, #0x1f9c000
//   0xcfea88  add  x8, x8, #0x290     ; &bitmapTablePtr
//   0xcfea8c  ldr  x8, [x8]           ; x8 = table (array of 64-bit words)
//   0xcfea90  mov  w9, w19            ; w19 = the bit index
//   0xcfea94  lsr  x10, x9, #3        ; x10 = bit >> 3
//   0xcfea98  and  x10, x10, #0x1ffffff8 ; clear the low three bits
//   0xcfea9c  ldr  x8, [x8, x10]      ; the word
//   0xcfeaa4  lsr  x8, x8, x9
//   0xcfeaa8  and  w0, x8, #1         ; return (word >> bit) & 1
//
// For bits 38 (0x26), 49 (0x31) and 50 (0x32) the word index is 0 under
// every reading of that sequence -- (38>>3)&~7 == (49>>3)&~7 == (50>>3)&~7
// == 0 -- so all three live in table word 0, at their own bit positions, and
// one OR-store sets all of them.
//
// The consumers are confirmed by disassembly, in the asset-download path:
//   0xbe6534  mov w1, #0x26 ; 0xbe653c bl 0xcfea60 ; 0xbe6540 tbz w0,#0
//   0xbe6690  mov w1, #0x32 ; 0xbe6694 bl 0xcfea60 ; 0xbe6698 tbz w0,#0
//   (bit 49 is read the same way at 0xbe6718)
//
// THE SWITCH. A compile-time constant, because the emulator opt-in file
// (sdmc:/switch/rr3-gfx.conf) is off limits for this experiment and an
// environment variable is not guaranteed to survive Eden's own process
// launch. Set to 1 to re-run the experiment.
//
// RESULT 2026-10-20 (archive 20261020-153215-eden-featbits1, 300 s, versus
// baseline 20261020-144906-eden-regnat1): THE FORCING MOVED NOTHING, and
// the reason is stronger than "the force did not work" -- THERE WAS NOTHING
// TO FORCE.
//
//   featbits: f=0 tbl=0x210e4f3560 w0=0xfffe1d7ffffffff5 forced=0xfffe1d7ffffffff5
//             b38=1 b49=1 b50=1 changed=0 writes=0 mask=0x6004000000000 on=1
//
// writes=0 on every one of the 67 samples: the host never wrote a byte,
// because bits 38, 49 and 50 were ALREADY SET in the guest's own bitmap.
// The dlgate line was byte-for-byte the baseline's (svc=0x0, qCount=0) and
// the "startMusic disabled during download" / "Bad config. Corrupted JSON
// config" / "AssetDownloadService" counts were 2 / 1 / 0, exactly as the
// baseline.
//
// WHY THE BITS WERE ALREADY SET: the bitmap is a COMPILE-TIME CONSTANT, not
// a parsed document. It is built by 0xcfe500 -- `0xcff164(&slot, 90, 1)`
// (90 words of all-ones) followed by eight constant AND masks on word 0 and
// one on word 1 -- and the value measured at run time (0xfffe1d7ffffffff5)
// is exactly what that static computation produces, bit for bit. Nothing
// in the run ever writes it. So the feature-bit lever is not merely
// ineffective, it is INEXISTENT: there is no document to supply and no bit
// to flip.
//
// The switch therefore defaults to 0: the shipped port must behave exactly
// as it did before this experiment, and the diagnostic costs one load per
// frame plus 67 log lines for no effect. Set it to 1 to reproduce the
// archive above.
#ifndef RR3_FORCE_FEATURE_BITS
#define RR3_FORCE_FEATURE_BITS 0
#endif

constexpr uint64_t kFeatBitsTableElfVa = 0x1F9C290ULL;
constexpr uint64_t kFeatBitsForceMask =
    (1ULL << 38) | (1ULL << 49) | (1ULL << 50);
constexpr unsigned kFeatBitsMaxLines = 200;

// One 64-bit word written into guest memory, or "not written".
//
// The mirror of readDlWord(): an address inside the guest image is written
// directly (guestImageContains is exact), and a pointer the guest itself
// published is written when it is plausible. Anything else is refused, and a
// refused write is reported as a refusal, never as a value.
bool writeDlWord(uintptr_t address, uint64_t value) {
    if (address == 0) {
        return false;
    }
    if (!guestImageContains(address, sizeof(uint64_t)) &&
        !dlPointerPlausible(address)) {
        return false;
    }
    *reinterpret_cast<volatile uint64_t*>(address) = value;
    return true;
}

// Forces the feature bits and says what it did.
//
// The write is RE-ASSERTED EVERY FRAME rather than done once, so that the
// experiment cannot be invalidated by the guest overwriting the word
// between the force and the guest's read. With the bitmap being the static
// constant it turned out to be, the repeat costs one load and one compare
// and changes nothing; the point of doing it per frame is that the RUN
// would have been meaningless if the guest did overwrite it.
//
// The log is change-triggered plus a heartbeat every 240 frames, so the
// archive shows (a) when the table first exists, (b) whether the guest ever
// cleared the bits we set, and (c) the bit values the guest's own reader
// would return for 38, 49 and 50.
void forceServerVariableFeatureBits(uint64_t frames) {
    static unsigned s_lines = 0;
    static uint64_t s_lastTable = 0;
    static bool s_tableSeen = false;
    static uint64_t s_writes = 0;

    if (s_lines >= kFeatBitsMaxLines) {
        return;
    }

    const uintptr_t bias = static_cast<uintptr_t>(resolveMainImageLoadBias());
    if (bias == 0) {
        return;
    }
    const DlWord slot = readDlWord(bias + kFeatBitsTableElfVa);
    if (!slot.readable) {
        return;
    }
    const uint64_t table = slot.value;
    if (table == 0 || !dlPointerPlausible(static_cast<uintptr_t>(table))) {
        // The bitmap does not exist yet. The reader creates it lazily (the
        // slow path at 0xcfea80 calls 0xcfe4fc, which allocates the table
        // and publishes the pointer), so "no table" is a normal state, not
        // an error -- and it is the state that says the guest never even
        // reached the code that would have filled it from a sync.
        return;
    }
    const DlWord word = readDlWord(static_cast<uintptr_t>(table));
    if (!word.readable) {
        return;
    }
    const uint64_t forced = word.value | kFeatBitsForceMask;
    const bool changed = forced != word.value;
    if (changed) {
        if (!writeDlWord(static_cast<uintptr_t>(table), forced)) {
            return;
        }
        ++s_writes;
    }

    const bool first = !s_tableSeen || table != s_lastTable;
    const bool beat = (frames % 240) == 0;
    if (!first && !changed && !beat) {
        return;
    }
    s_tableSeen = true;
    s_lastTable = table;
    ++s_lines;

    char tableText[40];
    formatDlValue(tableText, sizeof(tableText), bias,
                  static_cast<uintptr_t>(resolveMainImageSpanBytes()),
                  slot);
    char line[320];
    __builtin_snprintf(
        line, sizeof(line),
        "featbits: f=%llu tbl=%s w0=0x%llx forced=0x%llx b38=%u b49=%u b50=%u"
        " changed=%d writes=%llu mask=0x%llx on=%d",
        static_cast<unsigned long long>(frames), tableText,
        static_cast<unsigned long long>(word.value),
        static_cast<unsigned long long>(forced),
        static_cast<unsigned>((forced >> 38) & 1ULL),
        static_cast<unsigned>((forced >> 49) & 1ULL),
        static_cast<unsigned>((forced >> 50) & 1ULL),
        changed ? 1 : 0, static_cast<unsigned long long>(s_writes),
        static_cast<unsigned long long>(kFeatBitsForceMask),
        RR3_FORCE_FEATURE_BITS ? 1 : 0);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        line, 300, 0);
}

// CHECKED READS FOR THE FRAME-LOOP DIAGNOSTICS.
//
// Every value below is a probe, not something the guest needs, and the probes
// follow pointers the guest wrote. On Eden a wild address reads as zero; on
// the console it is a data abort, and the custom exception handler turns that
// into a silent process exit. The sixth console run died exactly so, at the
// read of `mgr + 0x10518` (far = image end + 0xf3b0, esr 0x92000007), after
// EGL and the first frames had already run.
//
// probeKernelReadable() rather than dlMemoryReadable(): the latter's one-page
// cache is confined to the sampler thread, and this runs on the render thread.
bool flReadable(uintptr_t address, size_t bytes) {
    if (address < 0x10000ULL || address >= 0x0000800000000000ULL) {
        return false;
    }
    if (guestImageContains(address, bytes)) {
        return true;
    }
    return probeKernelReadable(address) &&
           probeKernelReadable(address + bytes - 1);
}

bool flWritable(uintptr_t address, size_t bytes) {
    if (address < 0x10000ULL || address >= 0x0000800000000000ULL || bytes == 0) {
        return false;
    }
    MemoryInfo info0{};
    u32 pageInfo0 = 0;
    if (R_FAILED(svcQueryMemory(&info0, &pageInfo0, static_cast<u64>(address))) ||
        (info0.perm & Perm_Rw) != Perm_Rw) {
        return false;
    }
    const uintptr_t last = address + bytes - 1;
    if ((last & ~static_cast<uintptr_t>(0xFFF)) ==
        (address & ~static_cast<uintptr_t>(0xFFF))) {
        return true;
    }
    MemoryInfo info1{};
    u32 pageInfo1 = 0;
    return R_SUCCEEDED(svcQueryMemory(&info1, &pageInfo1, static_cast<u64>(last))) &&
           (info1.perm & Perm_Rw) == Perm_Rw;
}

template <typename T>
T flRead(uintptr_t address, T fallback) {
    return flReadable(address, sizeof(T))
        ? *reinterpret_cast<const volatile T*>(address) : fallback;
}

// The data packs ship a pre-saved player_profile.2.dat whose saved volume and
// musicVolume fields are both 0, which silences all 15 FMOD SFX/UI/Engine
// channel groups and pauses all music MP3s at startup. During the boot/menu
// load window (first 360 frames), detect that muted-profile state on CGlobal
// and restore RR3's native defaults (SFX=100, Music=50) via RR3's own setters
// (0x14068b0 / 0x1403544). After frame 360 this never runs again, so any
// volume changes the player makes in RR3's Settings menu are always respected.
void ensureDefaultAudibleProfileVolumes(uint64_t frames) {
    if (frames > 360ULL || (frames % 15ULL) != 1ULL) {
        return;
    }
    const rr3::FmodShimStats fstats = rr3::fmodShimStats();
    if (fstats.soundCreates == 0 && fstats.streamCreates == 0) {
        return;
    }
    const uintptr_t bias = static_cast<uintptr_t>(resolveMainImageLoadBias());
    if (bias == 0) {
        return;
    }
    const uintptr_t cell = flRead<uintptr_t>(bias + kMenuAssetGateCGlobalGotElfVa, 0);
    if (cell == 0) {
        return;
    }
    const uintptr_t cglobal = flRead<uintptr_t>(cell, 0);
    if (cglobal == 0 || !flReadable(cglobal, 0x10CC0ULL)) {
        return;
    }
    const uintptr_t audioEngine = flRead<uintptr_t>(cglobal + 0x198ULL, 0);
    if (audioEngine == 0) {
        return;
    }
    const int32_t sfxVol = flRead<int32_t>(cglobal + 0x100ULL, -1);
    const int32_t musicVol = flRead<int32_t>(cglobal + 0x104ULL, -1);
    const uintptr_t settingsPtr = cglobal + 0x10CA4ULL;
    const int32_t profVer = flRead<int32_t>(settingsPtr + 0ULL, -1);
    const int32_t profSfx = flRead<int32_t>(settingsPtr + 8ULL, -1);
    const int32_t profMusic = flRead<int32_t>(settingsPtr + 12ULL, -1);

    static bool s_loggedInitial = false;
    if (!s_loggedInitial) {
        s_loggedInitial = true;
        char diag[224];
        std::snprintf(diag, sizeof(diag),
                      "frame=%llu cglobal=0x%llx audio=0x%llx ver=%d "
                      "prof=(sfx=%d mus=%d) live=(sfx=%d mus=%d)",
                      static_cast<unsigned long long>(frames),
                      static_cast<unsigned long long>(cglobal),
                      static_cast<unsigned long long>(audioEngine),
                      static_cast<int>(profVer),
                      static_cast<int>(profSfx), static_cast<int>(profMusic),
                      static_cast<int>(sfxVol), static_cast<int>(musicVol));
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "audio-profile-check", frames, 0, diag);
    }

    const bool sfxMuted = (sfxVol == 0 && profSfx == 0);
    const bool musicMuted = (musicVol == 0 && profMusic == 0);
    if (!sfxMuted && !musicMuted) {
        return;
    }

    constexpr uint64_t kSetSfxVolumeElfVa = 0x14068B0ULL;
    constexpr uint64_t kSetMusicVolumeElfVa = 0x1403544ULL;
    using SetVolFn = void (*)(void*, int32_t);
    auto setSfxFn = reinterpret_cast<SetVolFn>(bias + kSetSfxVolumeElfVa);
    auto setMusicFn = reinterpret_cast<SetVolFn>(bias + kSetMusicVolumeElfVa);

    if (sfxMuted) {
        *reinterpret_cast<volatile int32_t*>(settingsPtr + 8ULL) = 100;
        setSfxFn(reinterpret_cast<void*>(cglobal), 100);
    }
    if (musicMuted) {
        *reinterpret_cast<volatile int32_t*>(settingsPtr + 12ULL) = 50;
        // Ensure MusicPlayer::enabled byte (cglobal + 0x148 + 18) is set when
        // the backing music stream object (cglobal + 0x148 + 8) exists.
        if (flRead<uintptr_t>(cglobal + 0x148ULL + 8ULL, 0) != 0) {
            *reinterpret_cast<volatile uint8_t*>(cglobal + 0x148ULL + 18ULL) = 1;
        }
        setMusicFn(reinterpret_cast<void*>(cglobal), 50);
    }
    char detail[192];
    std::snprintf(detail, sizeof(detail),
                  "frame=%llu restored sfx=%d->%d music=%d->%d",
                  static_cast<unsigned long long>(frames),
                  static_cast<int>(sfxVol), sfxMuted ? 100 : static_cast<int>(sfxVol),
                  static_cast<int>(musicVol), musicMuted ? 50 : static_cast<int>(musicVol));
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "audio-profile-unmute", frames, 0, detail);
}

// Legacy data packs shipped a zero-filled 128-byte profile.dat starting with
// 0xABCFFCBA instead of RR3's real PlayerProfile version (13). RR3's legacy
// profile.dat migrator (0x13a51fc) blindly memcpy'd those 128 bytes over
// CGlobal+0x10ca4 and saved the result into doc/player_profile.2.dat, zeroing
// bHudVisible (+73), bShowTSMNames (+100), bShowTSMAvatars (+101),
// bShowRaceInfo (+102), bShowMinimap (+103), nMinimapOpacity (+108), and
// related display flags. Whenever that exact 0xABCFFCBA fingerprint is present
// during startup, upgrade version to 13, restore RR3's stock display/HUD
// defaults (0x12f0f00), and mark SaveManager's profile dirty so player_profile
// persists cleanly and future player changes in RR3's Settings menu are kept.
void ensureDefaultHudProfileSettings(uint64_t frames) {
    const bool inBootWindow = (frames <= 360ULL);
    if (inBootWindow) {
        if ((frames % 15ULL) != 1ULL) {
            return;
        }
    } else if ((frames % 60ULL) != 1ULL) {
        return;
    }
    const uintptr_t bias = static_cast<uintptr_t>(resolveMainImageLoadBias());
    if (bias == 0) {
        return;
    }
    const uintptr_t cell = flRead<uintptr_t>(bias + kMenuAssetGateCGlobalGotElfVa, 0);
    if (cell == 0) {
        return;
    }
    const uintptr_t cglobal = flRead<uintptr_t>(cell, 0);
    if (cglobal == 0 || !flReadable(cglobal, 0x11400ULL)) {
        return;
    }
    const uintptr_t settingsPtr = cglobal + 0x10CA4ULL;
    const bool gyroOn = rr3::switchPlatformSettings().gyroEnabled;
    // When gyro steering is OFF, clear any stale accelerometerYValueCalibration
    // offset at G + 0x10CDC so residual Android tilt calibration cannot induce
    // constant rightward steering pull.
    if (!gyroOn && flWritable(cglobal + 0x10CDCULL, sizeof(float))) {
        if (flRead<float>(cglobal + 0x10CDCULL, 0.0f) != 0.0f) {
            *reinterpret_cast<volatile float*>(cglobal + 0x10CDCULL) = 0.0f;
        }
    }
    if (!inBootWindow) {
        return;
    }
    const uint32_t profVer = flRead<uint32_t>(settingsPtr + 0ULL, 0u);
    constexpr uint32_t kLegacyPoisonedProfileMagic = 0xABCFFCBAu;
    if (profVer != kLegacyPoisonedProfileMagic) {
        return;
    }

    const uint8_t oldHudVis = flRead<uint8_t>(settingsPtr + 73ULL, 0u);
    const uint8_t oldRaceInfo = flRead<uint8_t>(settingsPtr + 102ULL, 0u);
    const uint8_t oldMinimap = flRead<uint8_t>(settingsPtr + 103ULL, 0u);
    const int32_t oldMinimapAlpha = flRead<int32_t>(settingsPtr + 108ULL, 0);

    // Upgrade version to stock RR3 PlayerProfile version 13 so this migration
    // runs once per poisoned profile and never overrides future user settings.
    *reinterpret_cast<volatile int32_t*>(settingsPtr + 0ULL) = 13;
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 17ULL) = gyroOn ? 1u : 0u;  // horizonTiltOn
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 18ULL) = 0u;   // steeringAssistOn (off by default on fresh repair)
    if (flRead<int32_t>(settingsPtr + 20ULL, 0) == 0) {
        *reinterpret_cast<volatile int32_t*>(settingsPtr + 20ULL) = 7;  // ControlMethod = 7 (Wheel B / non-tilt)
    }
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 32ULL) = 1u;   // quickRaceOpponentsEnabled
    if (flRead<int32_t>(settingsPtr + 36ULL, 0) <= 0) {
        *reinterpret_cast<volatile int32_t*>(settingsPtr + 36ULL) = 3;  // quickRaceLapCount
    }
    if (flRead<float>(settingsPtr + 48ULL, 0.0f) <= 0.0f) {
        *reinterpret_cast<volatile float*>(settingsPtr + 48ULL) = 0.5f;  // vnAccelerometerSensitivityPercent
    }
    if (flRead<float>(settingsPtr + 52ULL, 0.0f) <= 0.0f) {
        *reinterpret_cast<volatile float*>(settingsPtr + 52ULL) = 0.5f;  // vnTouchSensitivityPercent
    }
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 72ULL) = 1u;   // bGhostRacingEnabled
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 73ULL) = 1u;   // bHudVisible
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 80ULL) = 1u;   // bSplitScreenBackground
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 100ULL) = 1u;  // bShowTSMNames
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 101ULL) = 1u;  // bShowTSMAvatars
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 102ULL) = 1u;  // bShowRaceInfo
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 103ULL) = 1u;  // bShowMinimap
    if (oldMinimapAlpha <= 0) {
        *reinterpret_cast<volatile int32_t*>(settingsPtr + 108ULL) = 102;  // nMinimapOpacity (stock 0x66)
    }
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 115ULL) = 1u;  // bMapZoom
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 116ULL) = 1u;  // bAutoContrast
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 117ULL) = 1u;  // bCameraShake
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 118ULL) = 1u;  // bGracefulResumeOn
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 119ULL) = 1u;  // bGradualResumeOn
    *reinterpret_cast<volatile int32_t*>(settingsPtr + 120ULL) = 0;   // nSteeringAssist (off by default on fresh repair)
    *reinterpret_cast<volatile uint8_t*>(settingsPtr + 144ULL) = 1u;  // m_bypassExternalDisplay
    *reinterpret_cast<volatile uint8_t*>(cglobal + 0x113ACULL) = 1u;  // live bShowHUD

    // Mark SaveManager's profile-dirty flag (+34, same write as 0x13a14d8) so
    // the repaired version-13 profile persists to doc/player_profile.2.dat.
    bool markedDirty = false;
    constexpr uint64_t kSaveManagerGotElfVa = 0x1F6D818ULL;
    const uintptr_t saveMgrCell = flRead<uintptr_t>(bias + kSaveManagerGotElfVa, 0);
    const uintptr_t saveMgr = (saveMgrCell != 0) ? flRead<uintptr_t>(saveMgrCell, 0) : 0;
    if (saveMgr != 0 && flReadable(saveMgr, 40ULL)) {
        *reinterpret_cast<volatile uint8_t*>(saveMgr + 34ULL) = 1u;
        markedDirty = true;
    }

    char detail[224];
    std::snprintf(detail, sizeof(detail),
                  "frame=%llu repaired 0x%x->13 hudVis=%u->1 raceInfo=%u->1 "
                  "minimap=%u->1 mapAlpha=%d->102 dirty=%d",
                  static_cast<unsigned long long>(frames),
                  static_cast<unsigned>(profVer),
                  static_cast<unsigned>(oldHudVis),
                  static_cast<unsigned>(oldRaceInfo),
                  static_cast<unsigned>(oldMinimap),
                  static_cast<int>(oldMinimapAlpha),
                  markedDirty ? 1 : 0);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "hud-profile-repair", frames, 0, detail);
}

// The frame loop, verbatim, on whichever thread the dispatch above chose.
//
// Two things are thread-dependent and are handled here rather than at the call
// site, so the body itself stays identical in both modes:
//
//   1. The PC sampler. startGuestPcSampler() targets threadGetCurHandle(), i.e.
//      whatever thread calls it, so starting it HERE keeps it pointed at the
//      thread that is actually inside onViewRenderJNI. Started on the main
//      thread while a worker renders, it would sample a parked main thread and
//      report the sentinel, which would read as a sampler failure.
//
//   2. The EGL current context. The null backend keeps s_currentContext in
//      process globals, so eglGetCurrentContext() already answers non-null from
//      any thread, but a real backend is per-thread, so the worker re-asserts
//      the current context for itself before the first guest call.
void* frameLoopDriver(void* opaque) {
    FrameLoopContext* context = static_cast<FrameLoopContext*>(opaque);
    GuestViewProbe& probe = *context->probe;
    void* jniEnvironment = context->jniEnvironment;
    void* activityObject = context->activityObject;
    const uintptr_t renderTarget = context->renderTarget;
    EGLDisplay display = context->display;
    EGLSurface surface = context->surface;
    const char* progressPath = context->progressPath;
    uint64_t& frames = context->frames;
    uint32_t& lastGlError = context->lastGlError;
    PadState& framePad = context->pad;
    padInitializeDefault(&framePad);

    {
        char diag[160];
        const uint32_t threadHandle =
            static_cast<uint32_t>(threadGetCurHandle());
        const EGLBoolean current = eglMakeCurrent(
            display, surface, surface, context->context);
        if (current == EGL_TRUE) {
            guestViewSetGlContextOwner(threadHandle);
        }
        __builtin_snprintf(diag, sizeof(diag),
                           "thread=0x%08x worker=%d makeCurrent=%d"
                           " currentCtx=%llx padInit=%d",
                           threadHandle, context->worker ? 1 : 0,
                           current ? 1 : 0,
                           (unsigned long long)eglGetCurrentContext(),
                           1);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "frame-loop-driver-enter", 284,
                            threadHandle, diag);
    }

    // Diagnostic only: samples the rendering thread's PC from a host thread so
    // the frozen frame-2 call can be attributed to a guest address. Stopped on
    // every exit path below, immediately after the loop.
    //
    // WIDENED 2026-10-04, and the reason matters more than the change. The
    // archived samples all read `phase=loop-host`, never `in-guest`:
    //
    //   phase=sample-raw i=1..7 phase=loop-host pc=0x8128a698 img=-1 elfva=0x0
    //
    // kSamplerPhaseInGuest is published immediately before onViewRenderJNI and
    // kSamplerPhasePostGuest immediately after it returns, so `loop-host` is
    // only reachable while this thread is UPSTREAM of the render call --
    // inside padUpdate, pumpGuestControllerInput, or cloudcell_pump.
    //
    // DO NOT read that as "the render call is never reached". It is a sampling
    // artifact: the sampler is a host thread competing with a main thread
    // burning a whole core, and it only got 8 samples where 75 ms over 75 s
    // should have produced ~1000. kDiagnosticThreadPriority is already the one
    // preemptive value libnx documents (0x3B) and raising it is not available,
    // because that is a Horizon-hardware semantic that Eden does not honour.
    // Every sample therefore predates the call; the sampler is then starved and
    // never observes the region that matters. Absence of samples here is
    // absence of CPU, not absence of execution.
    //
    // What the same run does prove, from the straddle latch rather than the
    // sampler: render-call-pre is emitted under `!g_renderStraddleEmitted
    // .exchange(true)`, i.e. on the FIRST call only, and render-call-post is the
    // very next statement after that call. Pre present + post absent therefore
    // means the first -- and so far only -- onViewRenderJNI never returned.
    // frames is incremented after the call, so the frame-loop counter is 0.
    // `gfx-stats frames=1` is the graphics layer's own tally, NOT this loop's
    // counter; reading it as "frame 1 completed" is what sent this file down a
    // two-hour wrong path in the first place.
    if (rr3::diagnosticCensusRequested(std::getenv("RR3_CENSUS"), "sdmc:/switch/rr3-census.conf")) {
        startGuestPcSampler();
        if (g_samplerStarted) runSamplerSelfTest();
    }
    g_samplerPhase.store(kSamplerPhaseFrameLoopHost, std::memory_order_relaxed);
    // THE FRAME'S THREE COSTS.
    //
    // WHY: the frame rate is a PHASE measurement (MEASURED 2026-11-04: the
    // menu phase runs at 4.8 fps and the race phase at 15..17 fps on Eden),
    // while the CPU is flat at 1.30..1.56 cores in every healthy round.  A
    // flat CPU with a 3x frame-rate spread means the extra time per frame is
    // WAITING, and nothing in the log says what it is waiting for.
    //
    // So the frame is split into the three things it can wait on:
    //
    //   tr   the guest's own render call (on Eden, an ARM64 program being
    //        emulated on an x86 host)
    //   tp   the port's own per-frame work and the input/Cloudcell pumps
    //   ts   eglSwapBuffers -- the PRESENT, i.e. the host's display path
    //   tt   the whole iteration
    //
    // These ride on the EXISTING per-frame census line, which is written every
    // 60 frames, so the instrument costs no extra log writes and cannot
    // change the thing it measures.  The values are the PREVIOUS iteration's,
    // because the census line is written before the swap it reports.
    uint64_t prevTopTick = 0;
    uint64_t prevRenderStartTick = 0;
    uint64_t prevRenderTick = 0;
    uint64_t prevSwapStartTick = 0;
    uint64_t prevSwapTick = 0;
    uint64_t prevInputTicks = 0;
    uint64_t prevJniTick = 0;
    uint64_t prevJniTexTick = 0;
    uint64_t prevJniStrTick = 0;
    uint64_t prevJniFileTick = 0;
    uint64_t prevJniOtherTick = 0;
    uint64_t prevFsTick = 0;
    uint64_t prevFsResolveTick = 0;
    uint64_t prevFsHit = 0;
    uint64_t prevFsMiss = 0;
    bool havePrevTiming = false;
    bool notedLiveMenu = false;
    bool notedRaceUi = false;
    unsigned slowLoadReports = 0;
    const uint64_t bootTimingHz = armGetSystemTickFreq();
    const uint32_t threadTickInfo = hosversionAtLeast(13, 0, 0)
        ? InfoType_ThreadTickCount : InfoType_ThreadTickCountDeprecated;
    while (probe.frameLoopActive) {
        // Pump Horizon OS applet notifications on the main thread every frame
        // so Home button, Sleep Mode, Dock/Undock, and Close Software work
        // cleanly on real Switch standalone NSP titles.
        if ((!context->worker && !appletMainLoop()) ||
            rr3::switchPlatformExitRequested()) {
            probe.frameLoopActive = false;
            g_frameLoopExitReason = "applet-exit";
            logFrameLoopExit(g_frameLoopExitReason, "applet-main-loop", frames,
                             probe, renderTarget);
            break;
        }
        rr3::serviceSwitchPlatformLifecycle(jniEnvironment, activityObject,
                                            frames);
        if (rr3::switchPlatformIsSuspended()) {
            while (probe.frameLoopActive && rr3::switchPlatformIsSuspended()) {
                if ((!context->worker && !appletMainLoop()) ||
                    rr3::switchPlatformExitRequested()) {
                    probe.frameLoopActive = false;
                    g_frameLoopExitReason = "applet-exit";
                    break;
                }
                rr3::serviceSwitchPlatformLifecycle(jniEnvironment,
                                                    activityObject, frames);
                svcSleepThread(33333333LL);  // ~30 Hz low-power suspend wait
            }
            rr3::serviceSwitchPlatformLifecycle(jniEnvironment, activityObject,
                                                frames);
            if (!probe.frameLoopActive) {
                logFrameLoopExit(g_frameLoopExitReason, "applet-suspend-exit",
                                 frames, probe, renderTarget);
                break;
            }
        }
        rr3::serviceSwitchKeyboardRequest(jniEnvironment, activityObject,
                                          frames);
        // The top of the iteration: everything below is inside this window.
        const uint64_t tickTop = armGetSystemTick();
        jniResetFrameTicks();
        fsResetFrameStats();
        // Publish the guest's own frame counter for the host sampler thread,
        // which labels its menu-gate samples with it. The frame loop is the
        // only place that knows it.
        g_guestFrameNumber.store(frames, std::memory_order_relaxed);
        // Placed BEFORE padUpdate, and that placement is the measurement.
        // Archive 20261004-060230-wedge3 (guard widened to frames < 3) produced
        // loop-top / after-pad-pump / after-cloudcell-pump exactly once each --
        // i.e. only for frame 1. Frame 2 satisfies frames < 3 just as frame 1
        // does, so if frame 2 emits nothing from any of the three steps, it
        // never reached the first of them, and the only statement between the
        // top of the loop body and that point is padUpdate. The emulator
        // services input over UDP (its log opens "UDP input server on
        // 127.0.0.1:26760" at startup), so a blocking padUpdate is a live
        // candidate for the whole wedge and this breadcrumb is what separates
        // it from the other two steps.
        if (frames < 3) {
            char pd[48];
            __builtin_snprintf(pd, sizeof(pd),
                              "wedge: step=before-pad-update f=%llu",
                              static_cast<unsigned long long>(frames));
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log", pd, 279, 0);
        }
        // Does the Cloudcell cell ever become non-zero, and when?
        //
        // cc-ptr-diag reads it ONCE, early, before the guest has had a chance to
        // publish, so a null there says nothing about the rest of the run. The
        // guest's constructor (0x1cbe028) writes the cell at 0x1cbe094, and
        // reverse-engineering says the only route to it is a virtual call on a
        // CloudcellService instance the guest does construct -- so the open
        // question is purely WHEN that call happens, if ever. Polling is the
        // cheapest way to answer it: one 4-secondly line, and the first
        // transition to non-zero names the frame in which it happened.
        //
        // Only meaningful when the host is not substituting its own object
        // (ccsynth=0, the default); with ccsynth=1 the cell holds s_ccBuf and
        // the line just confirms that.
        if ((frames % 240) == 0 && (gfxPerCallLog() || frames == 0)) {
            const uintptr_t pollGot = renderTarget + 0x00CB9FBCULL;
            const uintptr_t pollGlobal =
                *reinterpret_cast<const uintptr_t*>(pollGot);
            const uintptr_t pollCell =
                pollGlobal != 0
                    ? *reinterpret_cast<const uintptr_t*>(pollGlobal)
                    : 0;
            // CORRECTION 2026-10-17. This poll used to read GOT 0x1f6d5f50 and
            // reported 0 for 136 consecutive polls, which read as "term 1 is
            // false". It was meaningless: 0x1f6d5f50 is ~494 MB ABOVE the guest
            // image's upper bound 0x1fc7a99, so the poll was reading unmapped
            // memory. The real slot is 0x1f6df50, which is adrp #0x1f6d000 +
            // #0xf50 in the gate at 0x12aefb8, i.e. 0x980 above Cloudcell's
            // 0x1f6d5d0, not 0x180.
            //
            // 0x00CBA93C is not new arithmetic: it is kMenuLoaderDelta, which
            // this file has carried since 2026-10-12 with the comment "Menu
            // loader: GOT entry at ELF 0x1f6df50". The address was transcribed
            // wrong once and the wrong value was never range-checked.
            //
            // 0x00CBA93C is not new arithmetic: it is kMenuLoaderDelta, which
            // this file has carried since 2026-10-12 with the comment "Menu
            // loader: GOT entry at ELF 0x1f6df50". The address was transcribed
            // wrong once and the wrong value was never range-checked. (That
            // constant is declared inside the Cloudcell-install block below,
            // out of scope here, so it is spelled out again.)
            // Deltas, computed rather than done by hand. renderTarget is
            // base + 0x12B3614, so a guest vaddr's delta is vaddr - 0x12B3614:
            //
            //   0x00CB9FBC -> 0x1F6D5D0   Cloudcell cell  (0x12aecc8)
            //   0x00CBA93C -> 0x1F6DF50   term-1 cell     (0x12aefb8)
            //   0x00CBAF2C -> 0x1F6E540   onViewCreatedJNI singleton (0x12b35e8)
            //
            // 0x00CBA93C is also kMenuLoaderDelta, which this file has carried
            // since 2026-10-12 with the comment "Menu loader: GOT entry at ELF
            // 0x1f6df50" -- that comment was right and the poll's transcription
            // of it was not.
            //
            // NO RANGE CHECK AT RUNTIME, ON ANYTHING.
            //
            // A previous revision computed base = renderTarget - 0x12B3614 and
            // tested it against [0x100000, 0x1FC7A99]. That is the same mistake
            // one level down: `base` is itself a RUNTIME address
            // (0x2105xxxxxx), so the test could never pass, baseOk was
            // permanently false, and every GOT read behind it was reported as
            // 0x0 BY CONSTRUCTION. That is the true source of the last several
            // rounds of "singleton = 0x0" and "t1 = 0x0" -- not the guest.
            //
            // Nothing in this program is an ELF vaddr at run time, so there is
            // nothing here to check against ELF bounds. renderTarget + delta is
            // simply an address; if it is readable it is readable. After a
            // dereference the only defensible claim is non-zero.
            auto deref = [](uintptr_t p) -> uintptr_t {
                return p != 0 ? *reinterpret_cast<const uintptr_t*>(p) : 0;
            };
            const uintptr_t t1Global = deref(renderTarget + 0x00CBA93CULL);
            const uintptr_t t1Obj = deref(t1Global);
            const uintptr_t singletonCell =
                deref(renderTarget + 0x00CBAF2CULL);
            const uintptr_t singleton = deref(singletonCell);
            const uintptr_t sub280 =
                pollCell != 0
                    ? *reinterpret_cast<const uintptr_t*>(pollCell + 0x280)
                    : 0;
            // THE GATE'S OWN PRECONDITION.
            //
            // onViewCreatedJNI does:
            //   0x12b35e4  adrp x8, #0x1f6e000
            //   0x12b35e8  ldr  x8, [x8, #0x540]      ; GOT 0x1f6e540
            //   0x12b35ec  ldr  x0, [x8]
            //   0x12b35f0  cbz  x0, #0x12b35f8        ; NULL -> silent return
            //   0x12b35f4  b    #0x12ad504            ; else build term-1
            //
            // Calling onCreateJNI first did NOT make this non-null (cclife1:
            // onCreateJNI-pre/ret both logged, t1 still 0x0 across the run), so
            // either that export is not the producer or it needs something the
            // host has still not run. The host runs JNI_OnLoad (main.cpp:1239)
            // and initializeGuestMainConstructors (main.cpp:1269) AFTER
            // runGuestViewProbe (main.cpp:1176), so both are candidates for
            // whatever has to precede it. Read it rather than keep guessing.
            //
            // CORRECTED, and the correction is arithmetic-only. renderTarget is
            // base + 0x12B3614, so the delta for any guest vaddr is
            // vaddr - 0x12B3614. Computed rather than done by hand, because
            // doing it by hand is how this poll ended up reading 0x1F6E590
            // instead of 0x1F6E540 -- a 0x50 slip that stayed inside the image
            // and so was not caught by any range check:
            //
            //   0x00CB9FBC -> 0x1F6D5D0   Cloudcell cell  (0x12aecc8)  ok
            //   0x00CBA93C -> 0x1F6DF50   term-1 cell     (0x12aefb8)  ok
            //   0x00CBAF7C -> 0x1F6E590   WRONG by 0x50
            //   0x00CBAF2C -> 0x1F6E540   the onViewCreatedJNI singleton
            //
            // This is the one number that separates the two readings still
            // open for term 1: "the singleton was null so the builder never
            // ran" and "the singleton was fine so the builder ran but the
            // object did not appear". Both produce t1 = 0x0.
            //
            // LOG EVERY LEVEL OF BOTH CHAINS. A two-step dereference printed
            // only its final result, so "the cell is 0x0" could not say WHICH
            // level was zero -- the GOT slot, the cell, or the object. That is
            // exactly where a silent failure hides: the poll looked
            // trustworthy and still could not answer the question it was
            // written for. Three numbers per chain, no extra dereference of
            // anything not already read.
            const uintptr_t gotValue =
                deref(renderTarget + 0x00CBAF2CULL);
            const uintptr_t t1GotValue = deref(renderTarget + 0x00CBA93CULL);
            // THE NUMBER THAT CLOSES THE LOOP.
            //
            // S is the mtGLWrapper singleton, reached through GOT 0x1f6f970
            // (addend 0x1f97c88). S->0xc is the OpenGL ES MAJOR VERSION, written
            // once by 0x128a17c from glGetString(GL_VERSION) + sscanf("%d.%d").
            // The assert guard at 0x14851e8 silently returns when S->0xc < 3 and
            // asserts otherwise.
            //
            // ccdeliver13 proves the early context now answers
            // "OpenGL ES 3.2", so if S->0xc were 3 the run would die inside
            // bionicAssert2 ([[noreturn]], std::abort()). It did not die and it
            // logged no assert -- so S->0xc is evidently still below 3. Read it.
            // S->0x6c comes along because it is the guard's second term and
            // nothing in .text writes it.
            //
            // Same shape as the chains above, no guard of its own, and the delta
            // is computed rather than transcribed:
            //   0x1f6f970 - 0x1f6d5d0 = 0x23a0, so 0x00CB9FBC + 0x23a0
            // ONE dereference, not two. This was wrong for several rounds and it
            // produced a confident, wrong 3.2. The assert reporter reads:
            //
            //   0x148521c  adrp x9, #0x1f6f000
            //   0x1485220  ldr  x9, [x9, #0x970]     ; x9 = the cell address
            //   0x148524c  ldr  x10, [x9]            ; ONE deref -> S
            //   0x1485250  ldr  w10, [x10, #0xc]     ; S->0xc  (GLES major)
            //   0x1485254  cmp  w10, #3
            //   0x1485258  b.lt #0x1485274           ; skips ONE condition string,
            //                                             NOT the assert itself
            //
            // So 'S' is deref(renderTarget + 0x00CBC35C), full stop. Reading
            // deref(S) instead produced GLVER=3.2 from a different object, and
            // that wrong number is what made the early-context fix look proven.
            // Both S and S+1 are logged so the two can no longer be confused.
            const uintptr_t sOne = deref(renderTarget + 0x00CBC35CULL);
            const unsigned glMajor =
                sOne != 0 ? *reinterpret_cast<const unsigned char*>(sOne + 0x0c) : 0;
            const unsigned glMinor =
                sOne != 0 ? *reinterpret_cast<const unsigned char*>(sOne + 0x10) : 0;
            const unsigned glFlag6c =
                sOne != 0 ? *reinterpret_cast<const unsigned char*>(sOne + 0x6c) : 0;
            const unsigned glMajorDeeper =
                sOne != 0 ? *reinterpret_cast<const unsigned char*>(
                                deref(sOne) + 0x0c)
                           : 0;
            // THE LAST UNEXPLAINED OBSERVATION.
            //
            // The guard's four terms all read satisfied (measured, 136/136
            // polls), yet 0x14851e8 leaves no trace: no assert, no crash, and
            // the whole log contains ZERO '[A...' lines, so the guest never
            // routes anything to the host's __android_log_vprint either.
            //
            // The reporter's only side effect is two INDIRECT calls:
            //   0x128c054 -> GOT 0x1f77fd8 -> addend 0x1faa138  (.bss)
            //   0x128c4c4 -> GOT 0x1f781d0 -> addend 0x1faa340  (.bss)
            // A .bss function pointer is installed at run time. If either is
            // still zero the call would fault; the process does not fault, so
            // either they are valid or the call is never made. Reading them
            // settles which, and the addends say where they live.
            const uintptr_t repA = deref(renderTarget + 0x00CC49C4ULL);
            const uintptr_t repB = deref(renderTarget + 0x00CC4BBCULL);
            char cc[440];
            __builtin_snprintf(
                cc, sizeof(cc),
                "cc-cell-poll: f=%llu ss_got=0x%x ss_cell=0x%x ss_obj=%p"
                " t1_got=0x%x t1_cell=0x%x t1_obj=%p cc1=%s sub280=%p tag=%d"
                " synth=%d GLVER=%u.%u S6c=%u S=%p Sdeep=%u"
                " repA=0x%lx repB=0x%lx",
                static_cast<unsigned long long>(frames),
                (unsigned)gotValue,
                (unsigned)singletonCell,
                reinterpret_cast<void*>(singleton),
                (unsigned)t1GotValue,
                (unsigned)t1Global,
                reinterpret_cast<void*>(t1Obj),
                (pollCell != 0 &&
                 *reinterpret_cast<const uint8_t*>(pollCell + 0x4C1) != 0)
                    ? "1" : "0",
                reinterpret_cast<void*>(sub280),
                static_cast<int>(sub280 & 1ULL),
                gfxCloudcellSynthetic() ? 1 : 0,
                glMajor, glMinor, glFlag6c,
                reinterpret_cast<void*>(sOne),
                glMajorDeeper,
                static_cast<unsigned long>(repA),
                static_cast<unsigned long>(repB));
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                cc, 74, 0);
            // A LATE sample of the guest's Cloudcell ServerTimeManager.
            //
            // The three samples taken inside the /time exchange all happen
            // inside the guest's own JNI call, so they cannot say whether the
            // guest's server-time handler (raw 0x1cef2f8) runs LATER - on a
            // tick of the guest's own state machine rather than inside the
            // response delivery. This is the only place that can separate
            // "the handler never ran" from "the handler ran after the
            // exchange".
            //
            // THE 4-SAMPLE CAP IS REMOVED (2026-10-21). It made the probe
            // DEAD from about frame 960 onward: in a 16200-frame run that
            // left 94% of the run unobserved, so "the record never changed"
            // and "the probe stopped looking" were the same observation.
            // The cost is one sample per 240-frame tick - about 67 over a
            // whole run - and every field read lives on the record's or the
            // manager's own page, whose page query is already cached, so
            // the frame budget is untouched.
            rr3ServerTimeManagerProbe("late-poll", frames);
            // The cc::HttpRequestManager census, one compact line per
            // 240-frame tick, anchored to the guest's frame counter.
            rr3HttpManagerFrameTick(frames);
            // THE MENU GATE, all four terms, on the guest's own 240-frame
            // tick. This is the sample the guest's frame number anchors, and
            // it is also the ONE place the guest's own frame counter is the
            // right label: the host sampler thread carries the same probe
            // with the LAST frame number it saw, because the frame loop
            // stops around frame 120 and this tick then never comes round
            // again.
            sampleMenuGateTerms(frames, "frame");
            // The GUI-resolution list on the guest's own frame carrier too,
            // so the sample is anchored to the guest's frame counter.
            sampleImageResList(frames, "frame");
        }
        // The download-phase gate probe is NOT called here any more. It used
        // to be, under `if ((frames % 240) == 0)`, and the frame loop dies
        // at frame 2 in the collapsed run, so the probe sampled EXACTLY ONCE
        // per run -- a single reading, which is not a time series and cannot
        // answer "was the service ever created". It now runs on the host
        // sampler thread (samplerWorker), which keeps ticking after the
        // frame loop is gone. See pollDownloadPhaseGate() for the details.
        //
        // DIAGNOSTIC (STEP 1): force the server-variable feature bits. Every
        // frame, and BEFORE the guest's render call below, so the guest sees
        // the forced bits on the very first frame it can ask for them. The
        // switch is a compile-time constant; see the block above.
        if (RR3_FORCE_FEATURE_BITS) {
            forceServerVariableFeatureBits(frames);
        }
        padUpdate(&framePad);
        // --- wedge breadcrumbs -------------------------------------------
        // The progress marker truncates, and frame-loop-heartbeat (below,
        // ordinal 74) fires on iteration 0. If that heartbeat is missing the
        // loop died somewhere in iteration 0, so log the step we are ABOUT to
        // enter: the last line present names the wedge point. Bounded to the
        // first two iterations and the flags are already in the snapshot, so
        // this adds 8 lines for the whole run and no locking on the hot path.
        if (frames < 3) {
            const GuestActivitySnapshot bs =
                readGuestActivitySnapshot(renderTarget);
            char bdiag[320];
            __builtin_snprintf(
                bdiag, sizeof(bdiag),
                "wedge: step=%s f=%llu a4=%u a5=%u a6=%u surf=%dx%d fstate=%d"
                " contA=%u contR=%u splash=%u"
                " GATE a8=%d ac=%d b0=%d b4=%d d1=%u d4=%d",
                "loop-top", static_cast<unsigned long long>(frames),
                bs.glObjectsCreated, bs.landscapeApplied, bs.isLandscape,
                bs.width, bs.height, bs.frameState, bs.containerActive,
                bs.containerReady, bs.splashExit,
                // The gate is the five words render-head.py prints as hasFocus /
                // frameCounter. bl 0x12ae290 is reached only when
                // (a8!=b0 || ac!=b4) && d1!=0; otherwise the guest clears d4.
                bs.width, bs.height, bs.width2, bs.height2,
                bs.flag4d1, bs.frameCounter);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log", bdiag, 280, frames);
        }
        // A/B, added 2026-10-04. RESULT: NULL. Reverted to 1.
        //
        // Acceptance criteria were written down BEFORE the run, and none of the
        // three moved (archive 20261004-133108-pumpoff, 150 s, versus
        // 20261004-094723-nettoffline):
        //   render-call-post   0 -> 0
        //   mmap ok / fail     126 / 0  ->  126 / 0
        //   glShaderSource     92      ->  92
        //   error dialog       0       ->  0
        //   unmapped reads  510094    ->  510234   (noise)
        // The guest log grew from 354 KB to 520 KB during that run, which looks
        // like progress and is not: the extra lines are census-reg-class (170),
        // census-deref (99) and census-ord (160) samples taken while the same
        // fault loop runs. Log volume is not a progress metric here.
        //
        // A third reading, from the logs rather than another run, closes the
        // window completely. Between the call that returns (view-call-render
        // 265 -> view-render-ret 266) and the one that does not (render-call-pre
        // 285), the frame loop runs exactly three host actions:
        //   1. this pump            -- ruled out by the A/B above
        //   2. cloudcell_pump("frame") -- NEVER FIRED. Its log line is emitted
        //      only when the queue is non-empty, and the archived run has no
        //      site=frame line at all, only the JNI view path's before/after-
        //      created, -changed and -render sites. It was a no-op.
        //   3. padUpdate            -- completed: the wedge probes go
        //      before-pad-update (279) -> loop-top (280), so the call returned.
        // All three are no-ops, so the hang is in the guest's own onViewRenderJNI
        // when it is re-entered from this thread. That is the frame-loop draw
        // call, which is what RR3_FRAME_LOOP_RENDER controls.
#ifndef RR3_FRAME_LOOP_PUMP
#define RR3_FRAME_LOOP_PUMP 1
#endif
        uint64_t inputTicks = 0;
        const bool overlayToggleReady =
            notedLiveMenu || notedRaceUi || guestRaceScreenOpens() != 0 ||
            frames >= 120ULL;
        const bool moneyOverlayConsumed =
            rr3::pumpGuestMoneyEditor(frames, &framePad, notedLiveMenu,
                                      overlayToggleReady);
        if (RR3_FRAME_LOOP_PUMP && !moneyOverlayConsumed) {
            const uint64_t inputStart = armGetSystemTick();
            pumpGuestControllerInput(jniEnvironment, activityObject,
                                     reinterpret_cast<GuestPadHandle*>(&framePad), 1);
            inputTicks = armGetSystemTick() - inputStart;
        } else if (moneyOverlayConsumed) {
            rr3::updateSwitchRumble(&framePad, false, true, 0.0f, 0.0f, 0.0f,
                                    0.0f, 0.0f, frames);
        }
        if (frames < 3) {
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "wedge: step=after-pad-pump f=0", 281, 0);
        }

        // Where cloudcell_defer.h says the drain belongs: immediately before
        // onViewRenderJNI, outside every Cloudcell lock, early enough that the
        // same frame's CC_HttpRequestManager_Class::Update() (0x93ae04) sees
        // the completion. Logs only when the queue was non-empty.
        cloudcell_pump("frame", false);
        // Pump the captured Cloudcell continuation, if any. Same placement and
        // same shape as cloudcell_pump above, and for the same reason: on a real
        // device the response arrives on a JNI callback (the real Cloudcell
        // init at 0xbc2dec starts no thread of its own), so draining it from the
        // frame loop is what the host does, not a shortcut.
        //
        // NOT where this can first happen, though: the guest blocks inside the
        // renderTarget(...) call lower down in this same frame body, so this site
        // is unreachable for the run "ccmode" exists to fix. It stays, labelled
        // "frame" in the log, because it is the delivery site that runs when the
        // frame loop is alive -- and because with "ccmode" set, this is now a
        // SECOND chance rather than the only one.
        if (gfxCloudcellCompleteRequests()) {
            cloudcellPumpCompletion("frame");
        }
        if (frames < 3) {
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "wedge: step=after-cloudcell-pump f=0", 282, 0);
        }

        // Publishes the control window for the PC sampler: between the store
        // below and the store after the call, this thread is provably executing
        // onViewRenderJNI, so its sampled PC must be guest-resident.
        g_samplerPhase.store(kSamplerPhaseInGuest, std::memory_order_relaxed);

        // ---------------------------------------------------------------------
        // EXPERIMENT RAN, ANSWERED, AND THE ANALYSIS IT WAS TESTING IS WRONG.
        // Kept at 0 so nobody re-runs it by accident. Full record, because the
        // negative result is the valuable part.
        //
        // Archive 20261004-055738-forcetier, backend=null, 90 s:
        //     render-call-pre ... t4fc=4 p500=420 b4a4=1 b4a6=1 b50c=1 b50d=0
        //     frames=1  calls=415  draws=1/0
        //     no render-call-post
        //     cpu 14.42 / 29.81 / 45.09 / 60.17   (still +1.5 s per second)
        //
        // The write landed: the guest read back 4, not 5. And the render call
        // still never returned and frames never left 1. So the loop-exit story
        // built on `cmp w9, #4 / b.ne` at 0x12af190 is NOT what holds the frame
        // loop, and [rend+0x4fc] being 5 instead of 4 is a real but non-blocking
        // difference. Five inputs were refuted before this one (GL model with
        // p500 as an internal control, 22 android.os.Build fields, the
        // AndroidHigh.plist open, b50c proving the probe completed, and an
        // in-place patch of core.romfs's onlyWIFI XML) and a sixth was thrown out
        // as invalid rather than counted, because the path mapping never let it
        // reach the guest.
        //
        // The address cited in the earlier probe comment was itself off by one
        // instruction: 0x12af188 is `cmp w8, #0x12` (the [rend+0x4a0] cursor
        // compare); the id compare is 0x12af190. Same branch either way, but the
        // citation was wrong and is now correct.
        //
        // What this leaves: the 8 back edges into 0x12aebac were never all
        // accounted for. Only the 0x12af190 arm was tested, and it is not the
        // gate. The remaining candidates are the other arms of that same loop,
        // or a wait inside the loop body that no [rend+offset] probe can see.
        // ---------------------------------------------------------------------
        constexpr int32_t kForceTier = 0;
        if (kForceTier != 0) {
            const uintptr_t holder = *reinterpret_cast<const uintptr_t*>(
                renderTarget + kRenderArgSingletonDeltaFromRenderExport);
            if (holder != 0) {
                const uintptr_t obj =
                    *reinterpret_cast<const uintptr_t*>(holder);
                if (obj != 0) {
                    *reinterpret_cast<volatile int32_t*>(obj + 0x4fc) = kForceTier;
                }
            }
        }
        // --- render-call straddle (instrumentation only) ------------------
        // The `after-render-jni` breadcrumb below has never appeared, so this
        // pair is the one that has to be unambiguous: the pre line proves the
        // call was reached and records what the guest was handed, the post line
        // is the very next statement after the call and can only exist if the
        // call RETURNED. Pre present + post absent is therefore the wedge, with
        // nothing in between that can fail silently -- appendGuestBootLine
        // fflushes every line (recovery_guard.cpp) and never fsyncs, and the two
        // wedge lines above came out of this same thread and the same cached
        // handle. Exactly two lines for the whole run, latched on the FIRST
        // call rather than on `frames < 2`: the wedge has been the first call in
        // every archived run, and a frames-based gate would have emitted four
        // lines the first time a call ever did return.
        bool straddleOpen =
            !g_renderStraddleEmitted.exchange(true, std::memory_order_relaxed);
        if (straddleOpen) {
            // 768, not the 512 the other lines here use: this one carries 27
            // fields and a truncated tail would drop exactly the fields a
            // reader came for. The two buffers are in sibling scopes, so only
            // one is ever live.
            char diag[768];
            formatRenderCallStraddle(diag, sizeof(diag), "pre", renderTarget,
                                     jniEnvironment, activityObject, 2, 0);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "render-call-pre", 285,
                static_cast<unsigned long long>(threadGetCurHandle()), diag);
        }
        // A/B SWITCH, added 2026-10-04. DEFAULT IS OFF: do NOT re-enter the
        // guest render entry from the frame loop.
        //
        // The guest entry, called with the identical argument list
        // (env, activity, 2, 0), RETURNS on the first call -- the JNI View
        // render at ordinal 265, with `view-render-ret` at 266 -- and does not
        // return on the second, the one made from here at ordinal 285. The
        // whole View lifecycle around it is delivered and every callback
        // returns: created, changed, focus-ret, changed-ret, render-ret.
        //
        // So the guest is perfectly able to render and come back. What the
        // frame loop adds is a second entry into a guest that is already
        // mid-frame, and that is the one that never returns. The guest drives
        // its own rendering through the View callbacks; re-entering the draw
        // entry every tick is this probe's invention, not the game's contract.
        //
        // With it off, the loop still pumps the controller, still drains the
        // Cloudcell queue and still sleeps at 60 Hz -- it just stops poking the
        // draw entry. If frames climbs on its own, the guest was always able
        // to run and the wedge was ours.
        // A/B, added 2026-10-04. RESULT: P1 MET, P2 FAILED, and the change is
        // KEPT because P1 is decisive and the thing it removes is ours.
        //   P1  unmapped accesses: 510,234 reads / 436,526 writes
        //       -> 15 reads / 0 writes.                  PASS  (criterion <1000)
        //   P2  gfx-proc above 32: stayed at exactly 32.  FAIL
        //   P3  log still growing: yes, but the growth is census samples
        //       (census-ord 178 vs 5), not progress.        inconclusive
        // Plus, not in the original criteria:
        //   Eden log lines  948,823 -> 2,465      (388x smaller)
        //   CPU at t=90s       ~135 s -> 54.1 s  (-60%)
        //   render-call-post      0 -> 1         (the call now returns)
        //   guest-activity probe  0 -> 272, all 272 snapshots IDENTICAL
        //       (same eng, same engine pointer, same 1280x720, same cq1/cq2)
        // Archive 20261004-133537-framelooprender-off.
        //
        // So: the wedge was ours, it is gone, and the guest is now alive and
        // polling instead of faulting. What it is NOT doing is producing new
        // rendering -- gfx-proc is pinned at 32 and the activity snapshot never
        // changes.
        //
        // RETRACTED, later the same evening. "On Android the guest renders
        // because its View invalidates itself and the Choreographer posts a
        // frame callback" is a familiar architecture story, and it was never
        // measured against THIS guest. A scan of the image for Looper,
        // Handler, Choreographer, MessageQueue, SurfaceHolder, GLSurfaceView,
        // onDrawFrame and postDelayed returns ZERO hits for every one. There is
        // no Choreographer here to supply, so "add a View-driven draw loop" was
        // never a well-formed task -- it named a mechanism the guest does not
        // mention. What is actually true is only the first sentence: the guest
        // is alive and not producing new rendering, and the reason is unknown.
        // The same unmeasured-architecture move produced the content-root
        // reading, the frame-counter reading and the empty-stub reading earlier
        // the same day; three of four, all measured, all wrong.
        //
        // A/B 2026-10-04 afternoon. RESULT: NULL, and it is the useful kind --
        // it eliminates a whole hypothesis. Archive 20261004-134140-renderthread-worker.
        //
        //   P4  renderThread=worker requested=1   PASS (the experiment was real)
        //   P1  unmapped < 1,000: 944,979         FAIL
        //   P3  render-call-post == 1: post=0     FAIL
        //   P2  gfx-proc above 32: stayed 32      MEASUREMENT INVALID, see below
        //
        // So thread placement is NOT the cause. The call faults just as hard from
        // a guest worker thread with a real Android TLS (944,979) as it does from
        // the host main thread (510,234). That kills "the main thread is the
        // problem" and leaves "the call itself is bad from the second call on".
        //
        // P2 was my error and it is worth recording. `gfx-proc` was assumed to
        // count drawing. It does not: its 32 entries are ALL EGL/GL
        // initialisation queries (eglGetPlatformDisplayEXT,
        // glDebugMessageControlKHR, ...) with no draw and no swap among them, so
        // it could never have moved. The real drawing counters live in the
        // guest-activity snapshot as `gl=clears/drawArrays/drawElements/...`,
        // and there they read 1/3/0/635/191/2 -- the guest DID issue three
        // drawArrays and then stopped. A criterion built on the wrong counter
        // is worse than no criterion, because it reads as a null result.
        //
        // Current state, with this call off: 15 unmapped accesses, CPU -60%,
        // render-call-post=1, frame loop iterating, no deadlock (held_now=0,
        // parked_in_mutex_lock=0), guest alive and healthy -- and frozen on the
        // EA splash with splashExit=0 and three draw calls issued. It has
        // rendered its first frame and is waiting for whatever advances it.
        //
        // CORRECTION 2026-10-04, after archive 20261004-150736-framecap1 refuted
        // a frame-cap idea. The premise was wrong and it is worth stating
        // plainly: the frame loop's FIRST call is the one that never returns,
        // not a second one. `render-call-pre` is emitted under a latch so it
        // only ever appears once, which made this easy to misread as "the first
        // worked".
        //
        // What the evidence actually says:
        //   * the JNI view path's call at ordinal 265 RETURNS and is the one
        //     that issues the three drawArrays -- the EA splash. With this
        //     switch OFF the guest still shows clears=1 drawArrays=3, because
        //     that drawing happens on the JNI call, not here.
        //   * the frame loop's first call at ordinal 285 never returns, on the
        //     main thread or on a worker thread with a real Android TLS.
        // So a cap offers no useful configuration: 0 means "never call" (clean)
        // and 1 means "call the one that hangs".
        //
        // ---- 2026-10-11: re-tested and REFUTED, back to 0 (gui4) ----
        // The lines above are the 2026-10-04 record and stay as-is. The switch
        // was set to 1 on the theory that the 686 wall was what made re-entry
        // fatal. gui4 (archive 20261011-121916-gui4) reproduced the wedge at
        // once -- frames 24000 -> 10, threads 6 -> 1, guestLines 9036 -> 1511,
        // reaper asset PRESENT -> NULL-FIRST-WORD, main thread idle_ms=410806 --
        // so CloudCell initialising is not what unblocks re-entry.
        //
        // The trap worth recording: a ONE-OFF re-entry at frame 30 returns
        // (gui3 L4972 invoking, L5615 RETURNED) while per-frame re-entry from
        // ~frame 10 destroys the guest's threads. The frame-30 result does not
        // generalise to the loop, and reading it as if it did cost a run.
        //
        // Discriminator when this is ever re-opened, read draws ONLY -- calls/
        // frame is the host's own glGetError and says nothing about the guest:
        //   draws climbs       -> the guest renders once it is asked
        //   renders=6/0 again  -> still never asked
        //
        // CAVEAT on the straddle, found by review 2026-10-11: "pre present +
        // post absent" is NOT a unique signature of the wedge. Both lines are
        // gated on straddleOpen alone, never on this switch, so with the switch
        // at 0 they appear with no guest call at all (gui3 recorded both,
        // pre@4902 post@4918). The frame-30 call is not straddle-covered either:
        // g_renderStraddleEmitted is a one-shot latch that closes on frame 0.
        // Always confirm flr=0/1 in the frame-loop-driver line first, and treat a
        // missing post as ambiguous rather than conclusive.
        // The raise site of the fatal dialog, located 2026-10-04 by
        // tools/guest-analysis/xref-str.py, and it is a NULL, not a save:
        //
        //   0xcd1474  adrp x28, #0x1f6d000
        //   0xcd1478  ldr  x28, [x28, #0x5d0]     ; x28 = *(0x1f6d5d0)
        //   ...
        //   0xcd16fc  ldr  x0, [x28]
        //   0xcd1700  cbz  x0, #0xcd35c0          ; NULL -> raise
        //   0xcd35c0  adrp x0, #0x3a8000
        //   0xcd35c4  add  x0, x0, #0x462          ; GAMETEXT_GAME_DATA_FAILED_TO_LOAD_ERROR_MESSAGE
        //   0xcd35c8  bl  #0x13c3fc4               ; localize()
        //   0xcd35d0  ldr  x8, [x8, #0x5d8]        ; the alert object
        //
        // FDE [0xcd1014, 0xcd3648), 2445 insns. 0x1f6d5d8 is the neighbouring
        // global the render entry's fsm==4 path uses (0x12aeb5c), so this whole
        // family is the data/asset manager, which the localization function's
        // own key list confirms -- its neighbours are GAMETEXT_NO_WIFI,
        // GAMETEXT_FREE_STORAGE_SPACE, GAMETEXT_ASSET_DOWNLOAD.
        //
        // "Never constructed" and "constructed, first word null" are different
        // bugs with different fixes, and nothing logged so far tells them
        // apart, so both are read here. The bias is derived from renderTarget's
        // own known ELF VA rather than hard-coded, so it cannot drift.
        // Sampled at three times on purpose. The content-root global is the
        // thing the guest's own resolver gates on, and the obvious question --
        // "is it empty because nothing ever sets it, or because it has not been
        // set YET" -- is answered by reading it again later instead of by
        // writing to guest heap memory and finding out the hard way. If it
        // fills in on its own, there is nothing to fix here.
        const bool sampleContentRoot =
            frames < 2 || frames == 10 || frames == 60;
        if (sampleContentRoot) {
            static constexpr uint64_t kAssetSingletonElfVa = 0x1F6D5D0ULL;
            static constexpr uint64_t kRenderExportElfVa = 0x12B3614ULL;
            // The guest's content-root global, read by its own path resolver at
            // 0x12bf4dc as `*(0x1f78d30)`. See the long note at the read below.
            static constexpr uint64_t kContentRootElfVa = 0x1F78D30ULL;
            // The engine singleton and the only two fields the guest consults
            // before deciding it is mid-download. Disassembled at 0x12ad2e0
            // (FDE [0x12ad2e0, 0x12ad3b0)), the function that logs
            // "startMusic disabled during download" (string at 0x3902ff):
            //
            //   adrp x8,#0x1f6d000 ; ldr x8,[x8,#0x5d8]   engine = *(0x1f6d5d8)
            //   ldr  x8,[x8] ; cbz x8, log                   null        -> downloading
            //   ldr  x8,[x8,#0x10518] ; cbz x8, log         null        -> downloading
            //   ldp  x8,x9,[x8,#0xd8] ; cmp x9,x8 ; b.eq skip
            //                                                  unequal    -> downloading
            //
            // The last pair is a container's begin/end, so "unequal" reads as
            // "not empty". All three are read here so the next run names WHICH
            // one is true instead of leaving three candidates standing.
            static constexpr uint64_t kEngineSingletonElfVa = 0x1F6D5D8ULL;
            static constexpr uint64_t kEngineDownloadVecOff = 0x10518ULL;
            static constexpr uint64_t kContainerPairOff = 0xD8ULL;
            // 512, was 384: the DL neighbourhood alone adds ~130 chars, and
            // snprintf truncates the tail silently -- which is exactly where the
            // branch verdict now lives.
            char adiag[512];
            const uintptr_t renderRuntime = renderTarget;
            if (renderRuntime != 0) {
                const uint64_t bias =
                    static_cast<uint64_t>(renderRuntime) - kRenderExportElfVa;
                const uintptr_t slot = static_cast<uintptr_t>(bias + kAssetSingletonElfVa);
                const uintptr_t obj = flRead<uintptr_t>(slot, 0);
                const uintptr_t first = (obj != 0) ? flRead<uintptr_t>(obj, 0) : 0;
                // +0x8d is the byte the documented freeze turns on. The chain, as
                // recorded in jni_compat/classes/rr3_Platform.cpp's header:
                //
                //   AssetDownloadService::OnUpdate (0x3276b8)
                //     first instruction:  if (am[0x8d]) return;      (0x3276e0)
                //     ShowNoWifiMessage (0x323534) writes am[0x8d] = 1
                //     and the only writers back to 0 are CancelAllDownloads
                //     (0x31ffe0), ContinueDownloadingVia3G (0x31ff1c) and
                //     OnResume -- i.e. the dialog's own buttons.
                //
                // Read here because the guest logs "startMusic disabled during
                // download" while no NoWifi dialog is ever raised, so "is the
                // freeze latched" is not answerable from the alert log. The
                // neighbouring 8 bytes of u64 fields are read too: 0x88/0x90 are
                // the most likely homes for a queued-download size, and one line
                // is cheaper than a second probe.
                unsigned freeze = 0xFFFFFFFFu;
                unsigned long long q88 = 0, q90 = 0, q98 = 0;
                if (obj != 0) {
                    freeze = flRead<unsigned char>(obj + 0x8d, 0xFF);
                    q88 = flRead<unsigned long long>(obj + 0x88, 0);
                    q90 = flRead<unsigned long long>(obj + 0x90, 0);
                    q98 = flRead<unsigned long long>(obj + 0x98, 0);
                }
                // The three values that make the guest log
                // "startMusic disabled during download" (string 0x3902ff, tail
                // call at 0x12ad324; FDE [0x12ad2e0, 0x12ad3b0)).
                //
                // VERBATIM, re-disassembled 2026-10-05 after the earlier
                // transcription turned out to be wrong:
                //
                //   12ad2ec  adrp x8, #0x1f6d000
                //   12ad2f0  ldr  x8, [x8, #0x5d8]        x8 = *(0x1f6d5d8)
                //   12ad2f4  ldr  x8, [x8]                x8 = *x8      <-- EXTRA LEVEL
                //   12ad2f8  cbz  x8, #0x12ad318          null  -> downloading  [br 1]
                //   12ad2fc  mov  w9, #0x518
                //   12ad300  movk w9, #1, lsl #16         w9 = 0x10518
                //   12ad304  ldr  x8, [x8, x9]            x8 = x8[0x10518]
                //   12ad308  cbz  x8, #0x12ad318          null  -> downloading  [br 2]
                //   12ad30c  ldp  x8, x9, [x8, #0xd8]     container begin/end
                //   12ad310  cmp  x9, x8
                //   12ad314  b.eq #0x12ad32c              equal  -> OK path
                //                                                  unequal-> downloading [br 3]
                //
                // TWO THINGS THE OLD TRANSCRIPTION GOT WRONG, both of which
                // invalidated a day's conclusion:
                //
                //  1. It wrote `ldr x8,[x8,#0x10518]`. That encoding DOES NOT
                //     EXIST. An unsigned-offset LDR carries imm12 scaled by 8,
                //     so its reach is 0..0x7FE8; 0x10518 is past it, and as a
                //     32-bit scaled-by-4 form (0x4146) it is past the 0xFFF
                //     field too. The offset has to be built in a register, which
                //     is what movz/movk + `ldr [x8, x9]` does.
                //  2. Because it hid that register form, it also hid the
                //     `ldr x8,[x8]` at 0x12ad2f4. The field therefore lives in
                //     *(*(0x1f6d5d8)), NOT in *(0x1f6d5d8).
                //
                // This probe had been reading dlEngine+0x10518 -- one level too
                // high -- and reported "field is NULL, so branch 2". The value
                // the guest actually branches on, *dlEngine, was never read by
                // anything, so the branch it takes was simply unknown.
                // BRANCH VERDICT. Reported as a single token so the next run
                // names the branch instead of leaving three candidates standing.
                //   0 = guest reaches the OK path at 0x12ad32c (not downloading)
                //   1 = *dlEngine == 0            (cbz at 0x12ad2f8)
                //   2 = x8[0x10518] == 0         (cbz at 0x12ad308)
                //   3 = container begin != end   (cmp at 0x12ad310)
                //   ? = a plausibility guard tripped; dlGuard says which, so a
                //       skipped read can never masquerade as a verdict.
                unsigned long long dlEngine = 0, dlFirst = 0, dlVecPtr = 0,
                                    dlBegin = 0, dlEnd = 0;
                unsigned long long dlNb[5] = {0, 0, 0, 0, 0};
                int dlGuard = 0;
                const uint64_t dlEngineElf = bias + kEngineSingletonElfVa;
                dlEngine = flRead<unsigned long long>(
                    static_cast<uintptr_t>(dlEngineElf), 0);
                // A guest pointer worth dereferencing. Deliberately wide: the
                // guard exists to avoid faulting on the null page, not to judge
                // whether the value is "valid". A rejection is reported as
                // DLBR=? with dlGuard set, so it can never be mistaken for a
                // branch verdict.
                static constexpr uint64_t kPlausibleLo = 0x10000ULL;
                static constexpr uint64_t kPlausibleHi = 0x0000800000000000ULL;
                const bool dlEngineOk = dlEngine >= kPlausibleLo &&
                                        dlEngine < kPlausibleHi &&
                                        flReadable(dlEngine, 8);
                if (dlEngineOk) {
                    dlFirst = flRead<unsigned long long>(
                        static_cast<uintptr_t>(dlEngine), 0);
                } else {
                    dlGuard = 1;
                }
                const bool dlFirstOk =
                    dlEngineOk && dlFirst >= kPlausibleLo && dlFirst < kPlausibleHi &&
                    flReadable(dlFirst + kEngineDownloadVecOff, 8);
                if (dlFirstOk) {
                    dlVecPtr = flRead<unsigned long long>(
                        static_cast<uintptr_t>(dlFirst + kEngineDownloadVecOff), 0);
                    // Neighbourhood, -0x18..+0x10 around the field at 8-byte
                    // steps (w == 3 is the field itself). Present so "this one
                    // field is null" can be told apart from "this whole region
                    // of the object was never written" -- two bugs with
                    // different fixes, and the single field read cannot tell
                    // them apart.
                    for (int w = 0; w < 5; ++w) {
                        dlNb[w] = flRead<unsigned long long>(
                            static_cast<uintptr_t>(
                                dlFirst + kEngineDownloadVecOff - 0x18
                                + static_cast<unsigned>(w) * 8), 0);
                    }
                    if (dlVecPtr != 0) {
                        dlBegin = flRead<unsigned long long>(
                            static_cast<uintptr_t>(dlVecPtr + kContainerPairOff), 0);
                        dlEnd = flRead<unsigned long long>(
                            static_cast<uintptr_t>(dlVecPtr + kContainerPairOff + 8), 0);
                    }
                } else if (dlEngineOk) {
                    dlGuard = 2;
                }
                const char* dlBr =
                    (dlGuard != 0)   ? "?"
                    : (dlFirst == 0)    ? "1"
                    : (dlVecPtr == 0)   ? "2"
                    : (dlBegin != dlEnd) ? "3"
                                        : "0";

                // GATE D is read in its own every-frame block below, after this
                // one closes. It cannot live here: this block samples only 4
                // frames, and a change-triggered log that is only consulted on 4
                // frames is just a 4-sample log wearing a disguise.
                // The guest's CONTENT ROOT global, read for the same reason and
                // because its disassembly is unambiguous (ELF 0x12bf4dc):
                //
                //   ldrb w8,[x0,#1] ; cmp w8,#':' ; b.ne 0x12bf548
                //   ... adrp x8,#0x1f78000 ; ldr x8,[x8,#0xd30] ; ldrb w8,[x8]
                //   cbnz w8, 0x12bf5fc          -> name used as-is
                //   ... ldrb w8,[x20] ; cmp w8,#'/' ; b.ne 0x12bf6d8
                //   0x12bf6d8: mov w0, wzr      -> RETURNS 0, i.e. failure
                //
                // So a name with no volume prefix, when this global is empty and
                // the name is not absolute, cannot resolve. That is exactly the
                // shape of every failure the guest reports:
                //   LoadReadOnlyMappedFile failed getting full path:
                //       gui/processed/GlobalStyles.gui
                // while files/.depot/gui/processed/GlobalStyles.gui IS in
                // core.romfs and isAssetRelative() already knows the "gui/"
                // prefix. Measured, not inferred.
                unsigned long long rootPtr = 0;
                char rootText[64] = "<null>";
                // Raw head of the object the pointer designates. Dumped because
                // the next question is "is it safe to write, and how much", and
                // the only honest way to answer that is to look at the object's
                // own header rather than to assume a std::string layout:
                //   * if the 8 bytes at +0 are a heap pointer, the object is
                //     heap-allocated and its capacity is stated at +16;
                //   * if the bytes at +0 are the short string itself, the
                //     object is inline-SSO and the inline capacity is at least
                //     22 bytes, so a short write is still inside it.
                // Either way this is a read; nothing here writes guest memory.
                unsigned long long head[4] = {0, 0, 0, 0};
                {
                    const auto slotAddr =
                        static_cast<uintptr_t>(bias + kContentRootElfVa);
                    rootPtr = flRead<unsigned long long>(slotAddr, 0);
                    if (rootPtr != 0 && !flReadable(static_cast<uintptr_t>(rootPtr), 1)) {
                        __builtin_snprintf(rootText, sizeof(rootText), "<unreadable>");
                    } else if (rootPtr != 0) {
                        const auto objAddr = static_cast<uintptr_t>(rootPtr);
                        for (int w = 0; w < 4; ++w) {
                            head[w] = flRead<unsigned long long>(
                                objAddr + static_cast<unsigned>(w) * 8, 0);
                        }
                        unsigned i = 0;
                        for (; i + 1 < sizeof(rootText); ++i) {
                            const char c = flRead<char>(objAddr + i, '\0');
                            if (c == '\0') {
                                break;
                            }
                            rootText[i] = c;
                        }
                        rootText[i] = '\0';
                    }
                }
                __builtin_snprintf(adiag, sizeof(adiag),
                    "asset-singleton: frame=%u elfva=0x%llx bias=0x%llx slot=0x%llx"
                    " singleton=%llx first_word=%llx verdict=%s"
                    " am8d=%u(%s) q88=%llu q90=%llu q98=%llu"
                    " contentroot=0x%llx '%s' head=[%016llx %016llx %016llx %016llx]"
                    " DL eng=0x%llx@0x%llx first=0x%llx ptr=0x%llx"
                    " begin=%llu end=%llu empty=%d br=%s g=%d"
                    " nb=[%016llx %016llx %016llx %016llx %016llx]",
                    static_cast<unsigned>(frames),
                    static_cast<unsigned long long>(kAssetSingletonElfVa),
                    static_cast<unsigned long long>(bias),
                    static_cast<unsigned long long>(slot),
                    static_cast<unsigned long long>(obj),
                    static_cast<unsigned long long>(first),
                    obj == 0 ? "NULL-SINGLETON"
                             : (first == 0 ? "NULL-FIRST-WORD" : "PRESENT"),
                    freeze,
                    freeze == 0 ? "not-latched" : "LATCHED",
                    q88, q90, q98,
                    rootPtr, rootText,
                    head[0], head[1], head[2], head[3],
                    dlEngine, static_cast<unsigned long long>(dlEngineElf),
                    dlFirst, dlVecPtr,
                    dlBegin, dlEnd,
                    (dlBegin == dlEnd) ? 1 : 0, dlBr, dlGuard,
                    dlNb[0], dlNb[1], dlNb[2], dlNb[3], dlNb[4]);
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    adiag, 0, 0);
            }
        }

        // GATE D -- the single condition standing between the boot path and the
        // constructor that writes engine+0x10518. Read EVERY frame, not on the
        // 4-frame schedule above.
        //
        // In 0x14048c8 (FDE [0x14048c8,0x1404ac0)) the only path to
        //     0x1404994  bl 0x14045e0
        // runs through 0x1404ac0, whose result is 0 -- and only 0 -- when bit 2
        // of [*(0x1fb5328)+0x70] is set. 0x1fb5328 is the shared state of an
        // async worker. The engine's own string names the enclosing routine:
        // "system_InitialiseServices".
        //
        // Already measured, so the question is narrow rather than open. The
        // thread census independently reports start_elfva 0x1406f94 as a live
        // guest thread whose lr_elfva is 0x1404a3c -- inside 0x14048c8 -- so the
        // worker was spawned FROM this function, gates A/B/C did not return
        // early, and the future exists. Whether the ready bit ever lands is the
        // open half.
        //
        // CHANGE-TRIGGERED, and the first sample always logs so a baseline
        // exists even if nothing ever changes. A fixed schedule would report
        // "never" for a value that merely arrived after the last sample, which
        // is the same error as reading a bounded scan and concluding it had no
        // bound.
        // One-shot: report every mapped segment's owner/slave pair.
        //
        // The question this answers is "can guest .text be written at all",
        // and the answer is decided by a table walk rather than by any single
        // mapping path. Guest code is mapped as an owner/slave PAIR --
        // `ownerAddress` is a Perm_Rw alias the image bytes were copied into,
        // `targetAddress` is the Perm_Rx mapping the guest executes -- so
        // svcSetMemoryPermission cannot reach it. That is what
        // guest_view_probe.cpp:2165 recorded as "fails on guest .text" and
        // abandoned a NOP patch over; it asked the wrong API.
        // Supplementary ROOT-only PC sampler (root_pc_sampler.hpp, added
        // 2026-10-06). The census samples every thread and costs one
        // pause+context round trip per thread per pass, which measured out at
        // 0.079 Hz for the root thread -- far too slow to land inside a
        // function the guest only visits on its way to the wedge. This one
        // pauses ONE thread at kRequestedHz, and is inert until called.
        //
        // The census's own `if (pcGuest)` gate cannot be reused verbatim: in
        // the 420 s run all 33 root samples were host-nro, so a fast sampler
        // behind that gate would be silent for the whole out-of-range window
        // and would be indistinguishable from a sampler that never started.
        // That is why the worker added an explicit NOT-GUEST-IMAGE line.
        if (frames == 0 && gfxPerCallLog()) {
            rr3RootPcSamplerStart();
        }

        if (frames == 0 && gfxPerCallLog()) {
            reportSegmentOwnerSlave();

            // ---- install the container-teardown probe FIRST ----
            //
            // The order is load-bearing, and the previous order (permission
            // probe first, then install) was wrong. Both compute the SAME page:
            // the probe logged page=0x210762b000 and its svcSetMemoryPermission
            // returned rc=0, yet the install's own svcSetMemoryPermission on
            // that very page failed with stage=9 moments later. The only thing
            // between them is the probe's restore to Perm_Rx -- so the install
            // met the page on its SECOND Rx->Rw transition.
            //
            // The install is self-sufficient: it takes Perm_Rw itself
            // (rr3_deinfo_probe.cpp) and restores Perm_Rx itself. The old
            // "install needs Perm_Rw, so it must run after" comment was an
            // illusion created by the probe sitting in between. Running the
            // install first removes the second transition; the permission probe
            // below stays afterwards, purely as a diagnostic.
            {
                const uint64_t kProbeOff = 0xcd2aa0ULL;
                const uintptr_t guestCode =
                    static_cast<uintptr_t>(g_renderTarget) - 0x12B3614ULL + kProbeOff;
                ::rr3::DeInfoInstallReport rep{};
                const bool ok = ::rr3::rr3DeInfoInstall(guestCode, &rep);
                // 768, not 384. The permission verdict is the only thing this
                // line exists to carry now, and it does not fit: permBefore,
                // the pre-probe round trip, all five ladder Results, the
                // measured perm afterwards and the rollback's own perm. Adding
                // the widest plausible value for every field comes to ~618
                // bytes, which fits 640 with 21 to spare -- too little margin
                // to trust on a hand count, and a snprintf that silently
                // truncates leaves a half-written field at the end looking
                // like a real reading, which is the whole class of bug this log
                // line guards against. One bounded line, one write, frames==0
                // only, and the bound is still a bound.
                char inst[768];
                __builtin_snprintf(inst, sizeof(inst),
                                   "ok=%d stage=%d installed=%u site=0x%llx "
                                   "page=0x%llx "
                                   "tramp=0x%llx byteDist=%lld wrote=0x%08x "
                                   "jitCreateRes=%u permRwRes=0x%08x "
                                   "permRwPreRes=0x%08x "
                                   "permRestoreMode=%u alreadyInstalled=%u "
                                   "windowVerified=%u cbzTarget=0x%llx "
                                   "resume=0x%llx "
                                   "stub=[0x%08x 0x%08x 0x%08x 0x%08x] "
                                   "qPre=0x%08x permBefore=0x%x "
                                   "preRc=0x%08x preQ=0x%08x preFinal=0x%x "
                                   "ladderN=%u ladder=[0x%08x 0x%08x 0x%08x "
                                   "0x%08x 0x%08x] rung=%u "
                                   "permQ=0x%08x permFinal=0x%x exec=%u "
                                   "rb=%u rbRw=0x%08x rbQ=0x%08x rbFinal=0x%x "
                                   "rbExec=%u",
                                   ok ? 1 : 0, rep.stage, rep.installed,
                                   (unsigned long long)rep.siteVa,
                                   (unsigned long long)rep.pageVa,
                                   (unsigned long long)rep.trampolineVa,
                                   (long long)rep.branchDelta, rep.wordWritten,
                                   rep.jitCreateResult, rep.permRwResult,
                                   rep.permRwPreResult, rep.permRestoreMode,
                                   rep.alreadyInstalled,
                                   rep.windowVerified,
                                   (unsigned long long)rep.cbzTargetVa,
                                   (unsigned long long)rep.resumeVa,
                                   rep.stubWords[0], rep.stubWords[1],
                                   rep.stubWords[2], rep.stubWords[3],
                                   rep.permQueryResPre, rep.permBefore,
                                   rep.permPreRestoreRc, rep.permPreQueryRes,
                                   rep.permPreFinal,
                                   rep.permLadderLen,
                                   rep.permLadderRc[0], rep.permLadderRc[1],
                                   rep.permLadderRc[2], rep.permLadderRc[3],
                                   rep.permLadderRc[4], rep.permRestoreRung,
                                   rep.permQueryRes, rep.permFinal,
                                   rep.permExecFinal,
                                   rep.permRollbackResult,
                                   rep.permRollbackRwResult,
                                   rep.permRollbackQueryRes,
                                   rep.permRollbackFinal,
                                   rep.permRollbackExec);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "deinfo-install", ok ? 0u : 1u, 0, inst);
            }

            // The one measurement that decides whether patching is possible.
            //
            // There is NO owner/slave pair for this guest: the table walked
            // above comes back with segments=0, because the image goes through
            // mapNormalSegmentedRange (multi_dso_linker.cpp:979), which uses
            // plain `svcMapMemory` at L998. So the code-memory-handle route is
            // out, and what remains is the obvious one: a plain mapping should
            // be reachable by `svcSetMemoryPermission`.
            //
            // guest_view_probe.cpp:2165 records that it "fails on guest .text
            // (different memory block)" and dropped a NOP patch over it, but
            // never recorded WHICH call failed or with what result. This
            // measures it. Permissions only -- no guest byte is written -- so a
            // failure costs nothing and a success is a fact, not a story.
            const uint64_t kPageSz = 4096ULL;
            const uint64_t kProbeOff = 0xcd2aa0ULL;
            const uintptr_t guestCode =
                static_cast<uintptr_t>(g_renderTarget) - 0x12B3614ULL + kProbeOff;
            void* const page =
                reinterpret_cast<void*>(guestCode & ~(kPageSz - 1));
            char why[256];
            __builtin_snprintf(why, sizeof(why),
                               "guest_code=0x%llx page=0x%llx  Perm_R->Perm_Rw "
                               "on a plain svcMapMemory region",
                               (unsigned long long)guestCode,
                               (unsigned long long)(uintptr_t)page);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "guesttext-perm-start", 0, 0, why);
            const Result rc = svcSetMemoryPermission(page, kPageSz, Perm_Rw);
            __builtin_snprintf(why, sizeof(why),
                               "rc=%d module=%d desc=%d  => guest .text is %s",
                               (int)rc, (int)R_MODULE(rc), (int)R_DESCRIPTION(rc),
                               R_SUCCEEDED(rc) ? "WRITABLE via svcSetMemoryPermission"
                                               : "NOT writable that way");
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "guesttext-perm-result",
                                R_FAILED(rc) ? 1u : 0u,
                                (unsigned long long)rc, why);
            // RESTORE TO Perm_Rx, NOT Perm_R.
            //
            // libnx svc.h: Perm_R = BIT(0) is read-only, Perm_Rx = Perm_R|Perm_X,
            // and svcSetMemoryPermission "can be used to move back and forth
            // between Perm_None, Perm_R and Perm_Rw" -- i.e. it will not
            // return X. Restoring Perm_R here would strip EXECUTE from the
            // guest's .text page. The earlier version of this probe restored
            // Perm_R and claimed it "leaves no trace"; that claim was wrong.
            (void)svcSetMemoryPermission(page, kPageSz, Perm_Rx);

            // Does this page accept a SECOND Rx->Rw transition?
            //
            // The install failed with stage=9 on exactly this page moments ago,
            // and the only difference between the two calls was that the
            // install arrived second. Rather than infer "Eden refuses a repeat
            // remap" from a stage number, spend one syscall and one log line to
            // measure it. Restored to Perm_Rx again immediately below, so the
            // guest's page is left executable either way.
            const Result rc2 = svcSetMemoryPermission(page, kPageSz, Perm_Rw);
            __builtin_snprintf(why, sizeof(why),
                               "second_transition_rc=%d module=%d desc=%d => %s",
                               (int)rc2, (int)R_MODULE(rc2), (int)R_DESCRIPTION(rc2),
                               R_SUCCEEDED(rc2)
                                   ? "a repeat Rx->Rw on the same page IS allowed"
                                   : "a repeat Rx->Rw on the same page is REFUSED");
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "guesttext-perm-second",
                                R_FAILED(rc2) ? 1u : 0u,
                                (unsigned long long)rc2, why);
            (void)svcSetMemoryPermission(page, kPageSz, Perm_Rx);

            // The install used to live here, AFTER this restore. That order is
            // what produced stage=9: this restore hands the page back as
            // Perm_Rx, and the install then asked for Perm_Rw a second time on
            // the same page and was refused. It now runs before the probe, at
            // the top of this frames==0 block. The line above stays, so the
            // diagnostic still leaves the page exactly as it found it.
        }

        // Drain the probe. B is the sentinel the walk compares against, E is
        // the cursor. The loop terminates iff E >= B and (E-B) % 48 == 0, and
        // 48 is NOT a power of two, so `& 47` would be wrong.
        if (::rr3::rr3DeInfoInstalled()) {
            ::rr3::DeInfoSample sample{};
            if (::rr3::rr3DeInfoDrain(&sample)) {
                const bool ordered = sample.e >= sample.b;
                const uint64_t span = ordered ? (sample.e - sample.b) : 0;
                const bool strideOk = ordered && (span % 48ULL == 0ULL);
                char out[288];
                __builtin_snprintf(out, sizeof(out),
                                   "seq=%u B=0x%llx E=0x%llx span=0x%llx(%llu) "
                                   "E_ge_B=%d mod48=%d verdict=%s",
                                   sample.seq,
                                   (unsigned long long)sample.b,
                                   (unsigned long long)sample.e,
                                   (unsigned long long)span,
                                   (unsigned long long)span,
                                   ordered ? 1 : 0, strideOk ? 1 : 0,
                                   !ordered  ? "E_LT_B_NEVER_TERMINATES"
                                   : strideOk ? "TERMINATES"
                                              : "SPAN_NOT_MULTIPLE_OF_48");
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "deinfo-bounds", sample.seq, 0, out);
            }
        }

        if (renderTarget != 0 && frames < 600 && gfxPerCallLog()) {
            static constexpr uint64_t kRenderExportElfVa2 = 0x12B3614ULL;
            static constexpr uint64_t kAsyncFutureElfVa = 0x1FB5328ULL;
            static constexpr uint64_t kAsyncOnceElfVa   = 0x1FB5330ULL;
            static constexpr uint64_t kAsyncStateOff    = 0x70ULL;
            static constexpr uint64_t kGateLo = 0x10000ULL;
            static constexpr uint64_t kGateHi = 0x0000800000000000ULL;
            const uint64_t gbias =
                static_cast<uint64_t>(renderTarget) - kRenderExportElfVa2;
            const unsigned gOnce = flRead<unsigned char>(
                static_cast<uintptr_t>(gbias + kAsyncOnceElfVa), 0xFF);
            const unsigned long long gFut = flRead<unsigned long long>(
                static_cast<uintptr_t>(gbias + kAsyncFutureElfVa), 0);
            unsigned long long gSt70 = 0xFFFFFFFFFFFFFFFFULL;   // "not read"
            if (gFut >= kGateLo && gFut < kGateHi) {
                gSt70 = flRead<unsigned long long>(
                    static_cast<uintptr_t>(gFut + kAsyncStateOff), 0xFFFFFFFFFFFFFFFFULL);
            }
            const unsigned gBit2 = static_cast<unsigned>((gSt70 >> 2) & 1u);

            // GATES A and B of the same function, and the one that decides
            // whether 0x1405868 continues past 0x1405898 at all:
            //   0x14048e8 ldrb w8,[x0,#0x83] ; cbz w8,#0x14048f8   (A)
            //   0x14048f8 ldrb w8,[x0,#0x82] ; cbz w8,#0x1404940   (B)
            //   0x14058c8 ldrb w8,[x19,#0x85]                      (caller)
            // x0 into 0x14048c8 is the same object 0x1405868 was called with
            // (0x140588c `mov x19,x0`, x0 untouched before the bl at 0x1405894).
            // That object is read as the one at *(0x1f6d5d0) -- the data/asset
            // manager this probe already samples at +0x8d for the
            // AssetDownloadService freeze, and whose neighbours in the
            // localisation key list are NO_WIFI / FREE_STORAGE / ASSET_DOWNLOAD.
            // 0x82/0x83/0x85/0x8d being one flag cluster is suggestive, NOT
            // established, so the whole run of bytes is dumped and the reader
            // can see the cluster rather than trust the guess.
            unsigned ab82 = 0xFFu, ab83 = 0xFFu, ab85 = 0xFFu, ab8d = 0xFFu;
            unsigned long long abObj = 0;
            {
                static constexpr uint64_t kAssetMgrElfVa = 0x1F6D5D0ULL;
                abObj = flRead<unsigned long long>(
                    static_cast<uintptr_t>(gbias + kAssetMgrElfVa), 0);
                if (abObj >= kGateLo && abObj < kGateHi) {
                    const auto b = static_cast<uintptr_t>(abObj);
                    ab82 = flRead<unsigned char>(b + 0x82, 0xFF);
                    ab83 = flRead<unsigned char>(b + 0x83, 0xFF);
                    ab85 = flRead<unsigned char>(b + 0x85, 0xFF);
                    ab8d = flRead<unsigned char>(b + 0x8d, 0xFF);
                }
            }

            // ALL FOUR GATES ARE OPEN and the field is still null, so the
            // constructor must have run -- on an object that is not the one the
            // guest reads. Two candidates, and guessing between them is exactly
            // what produced the last wrong answer, so BOTH are read:
            //
            //   mgr   = *(0x1f6d5d0)   the data/asset manager. 0x1405868's x0
            //                               is very likely this, and it is the
            //                               object whose 0x82/0x83 gates were
            //                               just read above.
            //   eng   = *(*(0x1f6d5d8))  the engine. 0x12ad2ec-0x12ad304 reads
            //                               eng[0x10518] and it is NULL.
            //
            // Whichever one has a populated 0x10518 is the object the
            // constructor was given. If BOTH are null then the constructor did
            // not run and the gates are being satisfied by a different caller
            // than the traced one -- also a distinguishable answer, and neither
            // outcome is assumed here.
            unsigned long long mgr10518 = 0, eng10518 = 0, engNb[3] = {0, 0, 0};
            unsigned long long engPtr = 0;
            {
                const unsigned long long eng = flRead<unsigned long long>(
                    static_cast<uintptr_t>(gbias + 0x1F6D5D8ULL), 0);
                engPtr = (eng >= kGateLo && eng < kGateHi)
                    ? flRead<unsigned long long>(static_cast<uintptr_t>(eng), 0) : 0;
                if (engPtr >= kGateLo && engPtr < kGateHi) {
                    for (int w = 0; w < 3; ++w) {
                        engNb[w] = flRead<unsigned long long>(
                            static_cast<uintptr_t>(engPtr + 0x10508
                                + static_cast<unsigned>(w) * 8), 0);
                    }
                    eng10518 = engNb[1];
                }
                // The console's crash site: abObj + 0x10518 was unmapped there.
                if (abObj >= kGateLo && abObj < kGateHi) {
                    mgr10518 = flRead<unsigned long long>(
                        static_cast<uintptr_t>(abObj + 0x10518ULL), 0);
                }
            }
            static unsigned long long pOnce = 0xFFFFFFFFFFFFFFFFULL,
                                    pFut  = 0xFFFFFFFFFFFFFFFFULL,
                                    pSt70 = 0xFFFFFFFFFFFFFFFFULL;
            static unsigned pA82 = 0xFFu, pA83 = 0xFFu, pA85 = 0xFFu, pA8d = 0xFFu;
            static unsigned long long pMgr = 0xFFFFFFFFFFFFFFFFULL,
                                    pEng  = 0xFFFFFFFFFFFFFFFFULL,
                                    pEng0 = 0xFFFFFFFFFFFFFFFFULL;
            static unsigned long long pAObj = 0xFFFFFFFFFFFFFFFFULL;
            // THIRD candidate, and the one the static trace actually names.
            // 0x12b4428 `ldr x0,[x19]` / 0x12b4438 `ldr x0,[x19]` /
            // 0x12b4440 `bl 0x1405868`  =>  `this` is *(x19), and x19 in
            // [0x12b43a0,0x12b4448) is the object onViewRenderJNI hands to
            // 0x12aea7c -- which this file already resolves as
            // readGuestActivitySnapshot(renderTarget).renderer, and whose +0x4fc
            // is the word the render loop's exit test waits to become 4.
            // One more dereference than the other two candidates, so it is
            // exactly the kind of step that gets dropped.
            unsigned long long renPtr = 0, ren10518 = 0, renNb[3] = {0, 0, 0};
            unsigned r82 = 0xFFu, r83 = 0xFFu, r85 = 0xFFu, r88 = 0xFFu;
            unsigned r80w = 0xDEADBEEFu, r80w2 = 0xDEADBEEFu;
            unsigned q80 = 0xFFu, q81 = 0xFFu, q84 = 0xFFu;
            unsigned r86 = 0xFFu, r87 = 0xFFu;
            unsigned long long r80lo = 0xDEADBEEFDEADBEEFULL;
            // The SAME 8 bytes on the object the render entry itself writes:
            // 0x12aecb8 `str x0,[x19,#0x80]` in [0x12aea7c,0x12af358) stores the
            // return of bl 0x10b2f5c, a virtual time getter on the engine
            // singleton, and 0x12aec9c reads it back as a clamped frame delta.
            // If +0x80 is a monotonic clock, its high bytes are 0x00/0x7f here.
            // Reading both candidates is the discriminator: one of them is a
            // clock, the other is whatever the latch object really is.
            unsigned long long rn80 = 0xDEADBEEFDEADBEEFULL;
            {
                const GuestActivitySnapshot ns2 = readGuestActivitySnapshot(renderTarget);
                if (ns2.valid && ns2.renderer != 0 &&
                    static_cast<uint64_t>(ns2.renderer) >= kGateLo &&
                    static_cast<uint64_t>(ns2.renderer) < kGateHi) {
                    rn80 = flRead<unsigned long long>(
                        static_cast<uintptr_t>(ns2.renderer + 0x80), 0xDEADBEEFDEADBEEFULL);
                }
            }
            unsigned e82 = 0xFFu, e83 = 0xFFu, e85 = 0xFFu, e88 = 0xFFu;
            {
                const GuestActivitySnapshot rs = readGuestActivitySnapshot(renderTarget);
                if (rs.valid && rs.renderer != 0) {
                    renPtr = flRead<unsigned long long>(
                        static_cast<uintptr_t>(rs.renderer), 0);
                    if (renPtr >= kGateLo && renPtr < kGateHi &&
                        flReadable(static_cast<uintptr_t>(renPtr), 0x90)) {
                        for (int w = 0; w < 3; ++w) {
                            renNb[w] = flRead<unsigned long long>(
                                static_cast<uintptr_t>(
                                    renPtr + 0x10508
                                    + static_cast<unsigned>(w) * 8), 0);
                        }
                        ren10518 = renNb[1];
                        // Gates A and B, read on the object the static trace
                        // actually names, after reading them on `mgr` proved
                        // to be reading a different object entirely.
                        const volatile unsigned char* b =
                            reinterpret_cast<const volatile unsigned char*>(
                                static_cast<uintptr_t>(renPtr));
                        r82 = b[0x82]; r83 = b[0x83]; r85 = b[0x85]; r88 = b[0x88];
                        // The four bytes 0x80..0x83 as ONE word. Little-endian,
                        // with byte[0x82]=0x22 and byte[0x83]=0x08 the word must
                        // be 0x0822???? -- which is what a single 32-bit store
                        // at +0x80 would produce, and what two separate STRBs
                        // from the latch code (which store #1) cannot. Reading
                        // the word settles whether 0x80 is a coherent field or
                        // four unrelated bytes, for one load.
                        r80w = *reinterpret_cast<const volatile unsigned int*>(
                            static_cast<uintptr_t>(renPtr + 0x80));
                        // The previous run reported b[0x82] = 130 while the
                        // word read one instruction earlier implies b[0x82] =
                        // 34. Two reads of one address a few instructions apart
                        // cannot both be right, and the guest has five threads
                        // running against this object. So the whole run is read
                        // again here, word and bytes, in the opposite order:
                        // word-then-bytes above, bytes-then-word here. If the
                        // numbers differ between the two blocks it is a torn
                        // read under concurrency; if they agree, one of the two
                        // read paths has an addressing bug and the word is not
                        // a flag field at all. Either way it is decided by
                        // measurement rather than by picking the nicer number.
                        r80w2 = *reinterpret_cast<const volatile unsigned int*>(
                            static_cast<uintptr_t>(renPtr + 0x80));
                        const unsigned q80v = b[0x80], q81v = b[0x81], q84v = b[0x84];
                        q80 = q80v; q81 = q81v; q84 = q84v;
                        r86 = b[0x86]; r87 = b[0x87];
                        r80lo = *reinterpret_cast<const volatile unsigned long long*>(
                            static_cast<uintptr_t>(renPtr + 0x80));
                    }
                }
                if (engPtr >= kGateLo && engPtr < kGateHi) {
                    const auto b = static_cast<uintptr_t>(engPtr);
                    e82 = flRead<unsigned char>(b + 0x82, 0xFF);
                    e83 = flRead<unsigned char>(b + 0x83, 0xFF);
                    e85 = flRead<unsigned char>(b + 0x85, 0xFF);
                    e88 = flRead<unsigned char>(b + 0x88, 0xFF);
                }
            }
            // GATES E and F -- two levels ABOVE gate A, and until now never
            // read at all. In [0x12b43a0,0x12b4448), before the call:
            //   12b4414 ldr  x8,[x8,#0xe98] ; ldr w8,[x8]
            //   12b441c cbz  w8,#0x12b43c0          (E) *(0x1f78e98) must be != 0
            //   12b4420 ldrb w8,[x19,#0xa]
            //   12b4424 cbz  w8,#0x12b43c0          (F) renderer[0xa] must be != 0
            //   12b4440 bl   0x1405868
            // Either one being zero skips the call entirely, so the ctor, gates
            // A-D, and the whole of system_InitialiseServices never happen --
            // silently, with no log, because these are ordinary flag tests.
            //
            // x19 here is the render object (0x12b4428 `ldr x0,[x19]` is what
            // becomes `this`), and 0x1405868's `this` is `*(x19)` = ren. So E
            // and F gate the same object the constructor was given.
            unsigned gE = 0xFFFFFFFFu, gF = 0xFFu, gRenWord = 0xFFFFFFFFu;
            {
                const GuestActivitySnapshot es = readGuestActivitySnapshot(renderTarget);
                const unsigned long long gateGlobal = flRead<unsigned long long>(
                    static_cast<uintptr_t>(gbias + 0x1F78E98ULL), 0xFFFFFFFFULL);
                gE = static_cast<unsigned>(gateGlobal & 0xFFFFFFFFu);
                if (es.valid && es.renderer != 0 &&
                    static_cast<uint64_t>(es.renderer) >= kGateLo &&
                    static_cast<uint64_t>(es.renderer) < kGateHi &&
                    flReadable(static_cast<uintptr_t>(es.renderer), 12)) {
                    const volatile unsigned char* rb =
                        reinterpret_cast<const volatile unsigned char*>(
                            static_cast<uintptr_t>(es.renderer));
                    gF = rb[0x0a];
                    gRenWord = static_cast<unsigned>(*reinterpret_cast<
                        const volatile unsigned int*>(
                            static_cast<uintptr_t>(es.renderer + 8)));
                }
            }
            static unsigned pE = 0xFFFFFFFFu, pF = 0xFFu, pRW = 0xFFFFFFFFu;
            const bool gateUpChanged = (gE != pE) || (gF != pF) || (gRenWord != pRW);
            if (gateUpChanged) {
                pE = gE; pF = gF; pRW = gRenWord;
                char upLine[256];
                __builtin_snprintf(upLine, sizeof(upLine),
                    "gate-ef: frame=%u E[0x1f78e98]=%08x(renderer) pass=%d"
                    " F[renderer+0xa]=%02x pass=%d renderer+8=%08x"
                    " => 0x1405868 %s",
                    static_cast<unsigned>(frames), gE, gE ? 1 : 0,
                    gF, gF ? 1 : 0, gRenWord,
                    (gE && gF) ? "CALLED" : "SKIPPED");
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    upLine, 0, 0);
            }
            static unsigned pR82 = 0xFFu, pR83 = 0xFFu, pR85 = 0xFFu, pR88 = 0xFFu;
            static unsigned pR80 = 0xDEADBEEFu, pR80b = 0xDEADBEEFu, pR86 = 0xFFu, pR87 = 0xFFu;
            static unsigned long long pR80c = 0xDEADBEEFDEADBEEFULL,
                                    pRn80 = 0xDEADBEEFDEADBEEFULL;
            static unsigned pE82 = 0xFFu, pE83 = 0xFFu, pE85 = 0xFFu, pE88 = 0xFFu;
            static unsigned long long pRen = 0xFFFFFFFFFFFFFFFFULL,
                                    pRen0 = 0xFFFFFFFFFFFFFFFFULL;
            const bool abChanged = (gOnce != pOnce) || (gFut != pFut) ||
                                   (gSt70 != pSt70) || (ab82 != pA82) ||
                                   (ab83 != pA83) || (ab85 != pA85) ||
                                   (ab8d != pA8d) || (abObj != pAObj) ||
                                   (mgr10518 != pMgr) || (eng10518 != pEng) ||
                                   (engNb[0] != pEng0) || (ren10518 != pRen) ||
                                   (renNb[0] != pRen0) || (r82 != pR82) ||
                                   (r83 != pR83) || (r85 != pR85) || (r88 != pR88) ||
                                   (r80w != pR80) || (r80w2 != pR80b) ||
                                   (r80lo != pR80c) || (rn80 != pRn80) ||
                                   (r86 != pR86) || (r87 != pR87) ||
                                   (e82 != pE82) || (e83 != pE83) ||
                                   (e85 != pE85) || (e88 != pE88);
            if (abChanged) {
                pOnce = gOnce; pFut = gFut; pSt70 = gSt70;
                pA82 = ab82; pA83 = ab83; pA85 = ab85; pA8d = ab8d; pAObj = abObj;
                pMgr = mgr10518; pEng = eng10518; pEng0 = engNb[0];
                pRen = ren10518; pRen0 = renNb[0];
                pR82 = r82; pR83 = r83; pR85 = r85; pR88 = r88; pR80 = r80w;
                pR80b = r80w2; pR80c = r80lo; pRn80 = rn80; pR86 = r86; pR87 = r87;
                pE82 = e82; pE83 = e83; pE85 = e85; pE88 = e88;
                char gateLine[768];
                __builtin_snprintf(gateLine, sizeof(gateLine),
                    "gate-d: frame=%u pollopen=%d"
                    " ren=0x%llx ren+80u64=0x%016llx w=0x%08x/0x%08x"
                    " bytes[80=%u 81=%u 82=%u 83=%u 84=%u 85=%u 86=%u 87=%u 88=%u]"
                    " rend+80u64=0x%016llx"
                    " renNB=[0x%llx 0x%llx 0x%llx]"
                    " eng=0x%llx engAB[82=%u 83=%u 85=%u 88=%u]",
                    static_cast<unsigned>(frames), gBit2 ? 1 : 0,
                    renPtr, r80lo, r80w, r80w2,
                    q80, q81, r82, r83, q84, r85, r86, r87, r88,
                    rn80,
                    renNb[0], renNb[1], renNb[2],
                    engPtr, e82, e83, e85, e88);
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    gateLine, 0, 0);
            }
        }

        // ---------------------------------------------------------------------
        // SECOND onViewRenderJNI CALL -- the experiment the whole chain points
        // at, and the first one that is ours rather than the guest's.
        //
        // Measured, all of it:
        //   * [0x12b43a0] opens with `ldrb w8,[x0,#0xa]` -- that is gate F -- and
        //     the probe read renderer[0xa] = 0x4b, so the object this probe
        //     calls `renderer` is the one the guest actually enters.
        //   * 0x12b4428 / 0x12b4438 `ldr x0,[x19]` then 0x12b4440
        //     `bl 0x1405868`, so the constructor's `this` is *(renderer) = ren.
        //   * 0x140395c, entered from 0x12b4434 one instruction before that call,
        //     executes `0x14039d0 strb wzr,[x19,#0x83]` -- it CLEARS the byte
        //     gate A tests, and it reloads the engine singleton right after.
        //   * All of 0x12b4434 / 0x12b4440 lives inside onViewRenderJNI's call
        //     tree, and RR3_FRAME_LOOP_RENDER = 0 means we enter that tree
        //     exactly once, ever.
        //
        // So the latch at +0x83 can only be cleared by a call we never make
        // again, and the constructor can never run. Whether a second call lets
        // the latch move is one bounded experiment, and it is the difference
        // between "the engine never initialises this subsystem" and "our port
        // gives it one frame and walks away".
        //
        // DELIBERATELY NOT GUARDED BY RR3_FRAME_LOOP_RENDER. That switch exists
        // because the per-frame draw re-entry never returned; this is a single
        // extra call at a known frame, which is a different claim and must be
        // able to be tested independently of it. The change-triggered gate-d
        // line above is the instrument: it logs +0x10518 and the latch bytes
        // on any change, so a run that hangs inside the call still leaves the
        // last state on record.
        //
        // Acceptance, fixed before running:
        //   ren+0x10518 becomes non-zero  -> root cause confirmed and repaired
        //   or ren+0x82 / ren+0x83 move    -> the latch is live and reachable
        //   or neither, and the log stops  -> the call hangs; the guest's own
        //                                       log is then the only witness
        // PIXEL READBACK -- answers "did the guest actually draw", which no
        // counter on this backend can.
        //
        // On Mesa the guest's GL imports are bound by the dynamic linker
        // straight into libGLESv2, so draws=0/0 / compile=0 / tex=0 say
        // nothing about what the guest did -- they only say our wrappers were
        // bypassed. Two attempts to fix that (mesa4, mesa5) both wedged, the
        // second because -Wl,--wrap=X aliases __real_X to X, so defining X
        // ourselves recurses forever. Structural, not fixable by another
        // wrapper layer.
        //
        // THIS readback sidesteps the question. It runs in OUR code, not the
        // guest's, so it reaches the real driver regardless of how the guest
        // resolved anything, and it samples the back buffer before the loop
        // swaps.
        //
        // SAMPLED TWICE, and the second sample is the one that matters. The
        // first attempt read only at frame 30, which is roughly half a second
        // after boot -- long before the guest finishes loading its GUI layout
        // (guest ordinal ~900, and the files only became loadable in gui9,
        // archive 20261011-1541*gui9). It faithfully reported black, which
        // said nothing: nothing had been drawn YET.
        //
        // AND it only sampled a 32x32 patch at the screen centre. That is a
        // second design error of the same kind: a splash that letterboxes, or
        // puts its logo anywhere but dead centre, reads as black no matter how
        // much it drew. So the LATE sample scans the WHOLE back buffer and
        // reports coverage plus five probe points. "Non-zero anywhere" is the
        // question; "non-zero at one arbitrary spot" was never the right proxy.
        //
        // Acceptance, fixed before running:
        //   lit > 0       -> content IS on screen somewhere; a 32x32 centre
        //                     patch was simply the wrong window
        //   lit == 0      -> the guest really has nothing drawn, and THAT is
        //                     the bug -- not the plumbing, which gui9/gui13
        //                     proved end to end (128 mmaps, 78 opens, shaders
        //                     resolving, guestOpen on the .z strip returning 0)
        // On backend=null glReadPixels is a counted no-op, so the buffer stays
        // zero; only read these lines when gfxBackendName() is "mesa".
        const auto readbackAndLog = [](const char* when, unsigned frame) {
            // THE READBACK FOLLOWS THE VIEW SIZE, NOT A CONSTANT.
            //
            // MEASURED 2026-10-31 (archive
            // 20261031-004255-eden-rr3-q28-hd-screen-only): at a 2048x1152
            // view a fixed 1280x720 readback returns the BOTTOM LEFT CORNER
            // of the frame -- the capture was a four-times zoomed crop, and
            // the guest was drawing its 2D UI at the atlas' own pixel size.
            // A capture that lies about what is on screen is worse than no
            // capture: the glove detector reads the SAME buffer.
            // With the offscreen target the guest's picture has ALREADY been
            // scaled into the window by the blit, so the capture must read the
            // WINDOW, at the OUTPUT size.  Reading the view size out of a
            // 1280x720 buffer is how q67's capture came out mostly blank.
            const bool offscreen = hdTargetActive();
            const int vw = offscreen ? 1280 : gfxViewWidth();
            const int vh = offscreen ? 720 : gfxViewHeight();
            if (vw <= 0 || vh <= 0) {
                return;
            }
            if (offscreen) {
                guestViewSetHostBinding(true);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                guestViewSetHostBinding(false);
            }
            // THE TARGET ITSELF.  When the offscreen target is on, the
            // capture above reads the WINDOW (what the player sees).  This
            // reads the TARGET (what the guest actually drew into it), and
            // the pair is what separates the two candidates that are still
            // open after q75 (the window was flat and the viewport was
            // finally 2048x1152):
            //
            //   the target has the picture and the window does not
            //       -> the blit does not copy it;
            //   both are flat
            //       -> the guest did not render into the target.
            //
            // The file name starts with "frame-" so the harness archives it
            // with the other pictures.
            if (offscreen && g_hdTarget.fbo != 0) {
                static unsigned char* tpx = nullptr;
                static size_t tpxBytes = 0;
                const size_t tneed = static_cast<size_t>(g_hdTarget.width) *
                                     static_cast<size_t>(g_hdTarget.height) * 4u;
                if (tpx == nullptr || tpxBytes < tneed) {
                    std::free(tpx);
                    tpx = static_cast<unsigned char*>(std::malloc(tneed));
                    tpxBytes = (tpx != nullptr) ? tneed : 0;
                }
                if (tpx != nullptr && tpxBytes >= tneed) {
                    std::memset(tpx, 0, tneed);
                    guestViewSetHostBinding(true);
                    glBindFramebuffer(GL_FRAMEBUFFER, g_hdTarget.fbo);
                    glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    glReadPixels(0, 0, g_hdTarget.width, g_hdTarget.height,
                                 GL_RGBA, GL_UNSIGNED_BYTE, tpx);
                    char tpath[128];
                    std::snprintf(
                        tpath, sizeof(tpath),
                        "sdmc:/switch/rr3-native-rehost/frame-target-%06u.png",
                        frame);
                    rr3::writeFramePng(tpath, tpx, g_hdTarget.width,
                                       g_hdTarget.height);
                    glBindFramebuffer(GL_FRAMEBUFFER, 0);
                    guestViewSetHostBinding(false);
                }
            }
            // THE THIRD PLACE.  The window and the port's target are two
            // places the picture could be; the third is whatever framebuffer
            // the GUEST left bound after its frame.  If the guest renders
            // into its own FBO and never presents it, that FBO holds the
            // picture and neither of the other two does -- and no amount of
            // staring at the window would ever show it.
            //
            // Five points each, so the line is cheap; the PNGs above are the
            // expensive part and they only cover the two ends.
            if (offscreen && g_hdTarget.fbo != 0) {
                unsigned win[5] = {0, 0, 0, 0, 0};
                unsigned tgt[5] = {0, 0, 0, 0, 0};
                unsigned bnd[5] = {0, 0, 0, 0, 0};
                hdSampleFive(0, vw, vh, win);
                hdSampleFive(g_hdTarget.fbo, g_hdTarget.width, g_hdTarget.height,
                             tgt);
                const GLint bound = g_hdBoundAfterRender;
                const bool boundIsOurs =
                    (bound >= 0 && static_cast<GLuint>(bound) == g_hdTarget.fbo);
                if (bound > 0 && !boundIsOurs) {
                    hdSampleFive(static_cast<GLuint>(bound), g_hdTarget.width,
                                 g_hdTarget.height, bnd);
                }
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                char wdiag[320];
                std::snprintf(
                    wdiag, sizeof(wdiag),
                    "frame=%u boundAfterRender=%d viewport=%d,%d,%d,%d"
                    " errBeforeBlit=0x%x errAfterBlit=0x%x"
                    " win=[%08x %08x %08x %08x %08x]"
                    " tgt=[%08x %08x %08x %08x %08x]"
                    " bnd=[%08x %08x %08x %08x %08x]",
                    frame, static_cast<int>(bound),
                    static_cast<int>(g_hdViewportAfterRender[0]),
                    static_cast<int>(g_hdViewportAfterRender[1]),
                    static_cast<int>(g_hdViewportAfterRender[2]),
                    static_cast<int>(g_hdViewportAfterRender[3]),
                    static_cast<unsigned>(g_hdErrorBeforeBlit),
                    static_cast<unsigned>(g_hdErrorAfterBlit),
                    win[0], win[1], win[2], win[3], win[4],
                    tgt[0], tgt[1], tgt[2], tgt[3], tgt[4],
                    bnd[0], bnd[1], bnd[2], bnd[3], bnd[4]);
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    "hd-picture-location", 249, 0, wdiag);
            }
            // 2048x1536 RGBA is 12 MiB: too big for the stack, and this runs
            // on the frame-loop thread.
            static unsigned char* px = nullptr;
            static size_t pxBytes = 0;
            const size_t need = static_cast<size_t>(vw) * vh * 4;
            if (px == nullptr || pxBytes < need) {
                std::free(px);
                px = static_cast<unsigned char*>(std::malloc(need));
                pxBytes = (px != nullptr) ? need : 0;
                if (px == nullptr) {
                    return;
                }
            }
            std::memset(px, 0, need);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, vw, vh, GL_RGBA, GL_UNSIGNED_BYTE, px);

            unsigned long long lit = 0;      // pixels with any non-zero RGB
            unsigned int unique[4] = {0, 0, 0, 0};
            for (int i = 0; i < vw * vh; ++i) {
                const unsigned char* p = px + i * 4;
                if (p[0] | p[1] | p[2]) { ++lit; }
                ++unique[p[0] >> 6];
            }
            // Five probe points: four corners and the centre, so a log line is
            // enough to tell "blank" from "content somewhere unexpected".
            struct { int x, y; } probe[5] = {
                {8, 8}, {vw - 9, 8}, {8, vh - 9}, {vw - 9, vh - 9},
                {vw / 2, vh / 2}
            };
            char pts[5 * 9] = {};
            for (int k = 0; k < 5; ++k) {
                const unsigned char* p =
                    px + (static_cast<size_t>(probe[k].y) * vw + probe[k].x) * 4;
                std::snprintf(pts + k * 9, 9, "%02x%02x%02x", p[0], p[1], p[2]);
            }
            char diag[288];
            std::snprintf(diag, sizeof(diag),
                "%s frame=%u full %dx%d lit=%llu of %d px0=%02x%02x%02x%02x"
                " quads[r_bins=%u,%u,%u,%u] pts=[%s %s %s %s %s] glerr=0x%x",
                when, frame, vw, vh, lit, vw * vh,
                px[0], px[1], px[2], px[3],
                unique[0], unique[1], unique[2], unique[3],
                pts, pts + 9, pts + 18, pts + 27, pts + 36, glGetError());
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "view-pixel-readback", 249, 0, diag);

            // THE PICTURE. The numbers above say the back buffer is not
            // black; they cannot say what is ON it, and "is the main menu
            // open" is not a question a colour triple can answer. So write
            // the frame out as a PNG.
            //
            // The file name carries the frame number, because the question
            // is not "what does one frame look like" but "does the picture
            // change once the front end is up".
            {
                char path[128];
                std::snprintf(path, sizeof(path),
                    "sdmc:/switch/rr3-native-rehost/frame-%06u.png", frame);
                const bool wrote = rr3::writeFramePng(path, px, vw, vh);
                char pdiag[192];
                std::snprintf(pdiag, sizeof(pdiag),
                    "frame=%u png=%s path=%s", frame,
                    wrote ? "ok" : "FAILED", path);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "view-frame-png", 249, 0, pdiag);
            }
        };

        // Capture the framebuffer SEVERAL times across the run, not once.
        // The question is not "what does one frame look like" but "does the
        // picture change once the front end is up", and a single late sample
        // cannot answer that -- it is the same mistake the EARLY sample made
        // (frame 30, half a second after boot, before anything was drawn).
        //
        // The schedule is DENSE EARLY and sparse later, and that is measured,
        // not guessed: in the lockstep3 archive the front-end probe reads
        // f=136 at t=159 s, and the render loop only reaches f=22560 much
        // later, so the front end is on screen while the frame counter is
        // still tiny. A schedule that started at frame 3000 would have
        // missed exactly the moment worth seeing -- and a run that dies at
        // 60 s (Eden does that) would have produced no picture at all.
        //
        // The first capture keeps the old "LATE" label so that archives
        // before and after this change can be compared on the same label.

        if (gfxFrameCaptureEnabled() && renderTarget != 0 && frames == 30) {
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "second-render: frame=30 invoking onViewRenderJNI a second time",
                0, 0);
            hdTargetBind();
            reinterpret_cast<void (*)(void*, void*, int, uint32_t)>(renderTarget)(
                jniEnvironment, activityObject, 2, 0);
            hdTargetBlit(1280, 720);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "second-render: frame=30 RETURNED", 0, 0);
            if (!gfxNullActive()) {
                readbackAndLog("EARLY", frames);
            }
        }

        // THE GUEST'S OWN FRAME, TIMED.  This is the one that is emulated on
        // Eden and native on a console, so the two are not comparable -- but
        // the SHARE of the frame it takes is the question.  It is declared
        // out here because the swap below needs it.
        uint64_t tickRenderStart = tickTop;
        uint64_t tickRender = tickTop;
        if (RR3_FRAME_LOOP_RENDER) {
        // Invalidate dlMemoryReadable's page cache at the start of every frame
        // so unmapped pages after race exit/teardown can never Data-Abort.
        g_dlReadableGen.fetch_add(1, std::memory_order_relaxed);
        // Pre-arm scene depth & cockpit mask capture BEFORE onViewRenderJNI so
        // Frame 1 of entering a race/cockpit already captures depth & cockpitDepthTex!
        // Note: Hardware 2-stage cockpit alpha mask (two full-screen FBO resolves)
        // is ONLY needed when Weather >= Sunset/Windy/Rain/Storm or SSR is active;
        // on clear dry daylight, 1-tap uDepthTex masks the cockpit with 0 extra FBO blits!
        {
            const rr3::TimeTrialLiveState& preTt = rr3::timeTrialLiveState();
            if (preTt.inRaceScene) {
                const rr3::platform::SwitchSettings& prePs =
                    rr3::switchPlatformSettings();
                const float preSsr =
                    rr3::platform::ssrStrengthForSettings(prePs);
                const int preWeather = static_cast<int>(prePs.weatherMode);
                const bool preCockpit =
                    (rr3::timeTrialActiveRaceCamView() == 1);
                const bool preNeedCockpitMask =
                    preCockpit && (preWeather >= 2 || preSsr > 0.001f);
                const bool preNeedSceneDepth =
                    (prePs.ssaoLevel != platform::SsaoLevel::Off) ||
                    (preSsr > 0.001f) ||
                    (preWeather >= 2);
                rr3::guestViewConfigureSceneDepthCapture(preNeedSceneDepth,
                                                         preNeedCockpitMask);
                // Update AC live cockpit OLED dashboard BEFORE queuing current frame draws
                // so glCompressedTexSubImage2D never stalls behind the in-flight GPU frame!
                if (!gfxNullActive()) {
                    rr3::liveDashHudTick();
                }
            } else {
                rr3::guestViewConfigureSceneDepthCapture(false, false);
            }
        }
        hdTargetBind();
        const bool sampleMenuCpu =
            gfxPerCallLog() && bootTimingHz != 0 &&
            (frames == 220 || frames == 450 || frames == 510 || frames == 1200);
        const bool trackLoad = !notedRaceUi && slowLoadReports < 64 && bootTimingHz != 0;
        const bool measureCpu = trackLoad || sampleMenuCpu;
        u64 cpuStart = 0;
        const bool cpuAvailable = measureCpu &&
            R_SUCCEEDED(svcGetInfo(&cpuStart, threadTickInfo, CUR_THREAD_HANDLE,
                                   TickCountInfo_Total));
        if (trackLoad) jniBeginThreadCallTiming();
        if (sampleMenuCpu) bionicResetThreadSleepStats();
        tickRenderStart = armGetSystemTick();
        reinterpret_cast<void (*)(void*, void*, int, uint32_t)>(renderTarget)(
            jniEnvironment, activityObject, 2, 0);
        tickRender = armGetSystemTick();
        if (sampleMenuCpu) {
            u64 cpuEnd = 0;
            const bool cpuMeasured = cpuAvailable &&
                R_SUCCEEDED(svcGetInfo(&cpuEnd, threadTickInfo, CUR_THREAD_HANDLE,
                                      TickCountInfo_Total)) && cpuEnd != 0 && cpuEnd >= cpuStart;
            const uint64_t wallUs = (tickRender - tickRenderStart) * 1000000ULL / bootTimingHz;
            const uint64_t cpuUs = cpuMeasured ? (cpuEnd - cpuStart) * 1000000ULL / bootTimingHz : 0;
            uint64_t usleepUs = 0, nanosleepUs = 0;
            uint32_t usleepCalls = 0, nanosleepCalls = 0;
            uintptr_t sleepCaller = 0;
            bionicReadThreadSleepStats(&usleepUs, &usleepCalls, &nanosleepUs,
                                       &nanosleepCalls, &sleepCaller);
            char detail[256];
            std::snprintf(detail, sizeof(detail),
                          "frame=%llu wall_us=%llu cpu_us=%llu cpu_ok=%d"
                          " usleep_us=%llu(%u) nanosleep_us=%llu(%u) caller=0x%llx",
                          static_cast<unsigned long long>(frames + 1),
                          static_cast<unsigned long long>(wallUs),
                          static_cast<unsigned long long>(cpuUs), cpuMeasured ? 1 : 0,
                          static_cast<unsigned long long>(usleepUs), usleepCalls,
                          static_cast<unsigned long long>(nanosleepUs), nanosleepCalls,
                          static_cast<unsigned long long>(sleepCaller));
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "frame-cpu-sample", frames + 1, 0, detail);
        }
        uint64_t jniCallTicks = 0;
        const char* jniSite = trackLoad ? jniEndThreadCallTiming(&jniCallTicks) : "none";
        if (trackLoad && tickRender - tickRenderStart >= bootTimingHz) {
            ++slowLoadReports;
            u64 cpuEnd = 0;
            const bool cpuMeasured = cpuAvailable &&
                R_SUCCEEDED(svcGetInfo(&cpuEnd, threadTickInfo, CUR_THREAD_HANDLE,
                                      TickCountInfo_Total)) && cpuEnd != 0 && cpuEnd >= cpuStart;
            const uint64_t wallMs = (tickRender - tickRenderStart) * 1000 / bootTimingHz;
            const uint64_t cpuMs = cpuMeasured ? (cpuEnd - cpuStart) * 1000 / bootTimingHz : 0;
            char detail[320];
            std::snprintf(detail, sizeof(detail),
                          "frame=%llu thread=0x%x wall_ms=%llu thread_cpu_ms=%llu cpu_measured=%d"
                          " jni_top=%s jni_top_ms=%llu",
                          static_cast<unsigned long long>(frames + 1), threadGetCurHandle(),
                          static_cast<unsigned long long>(wallMs),
                          static_cast<unsigned long long>(cpuMs), cpuMeasured ? 1 : 0,
                          jniSite, static_cast<unsigned long long>(jniCallTicks * 1000 / bootTimingHz));
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                notedLiveMenu ? "slow-pre-race-render" : "slow-startup-render",
                                frames + 1, 0, detail);
        }
        if (!rr3::guestFmodUsesRealLibrary()) rr3::fmodShimPumpFrame();
        ensureDefaultAudibleProfileVolumes(frames);
        ensureDefaultHudProfileSettings(frames);
        // WHAT THE GUEST'S FRAME LEFT BEHIND.  Recorded before the blit,
        // because the blit rebinds framebuffer 0 and would erase the
        // evidence.
        //
        // The census is the answer to "where does the picture live": the
        // framebuffer bound at the END of the guest's frame is the one it
        // presented into, and the last NON-ZERO framebuffer it bound is the
        // one it rendered the scene into.  One line every sixty frames
        // keeps the whole run visible without a line per frame.
        {
            const GuestViewGlStats stats = guestViewGlStats();
            static unsigned s_census = 0;
            ++s_census;
            const bool want =
                gfxPerCallLog()
                    ? ((s_census % 60u == 1u) ||
                       stats.fboBindChanges != g_hdLastBindChanges)
                    : (s_census == 1u || s_census == 180u ||
                       (s_census % 600u) == 0u);
            g_hdLastBindChanges = stats.fboBindChanges;
            if (want) {
                // Use the tracer's already-maintained FBO/viewport state instead of
                // issuing synchronous glGetIntegerv() pipeline queries every frame.
                g_hdBoundAfterRender = static_cast<GLint>(stats.lastBoundFramebuffer);
                g_hdViewportAfterRender[0] = static_cast<GLint>(stats.lastViewport[0]);
                g_hdViewportAfterRender[1] = static_cast<GLint>(stats.lastViewport[1]);
                g_hdViewportAfterRender[2] = static_cast<GLint>(stats.lastViewport[2]);
                g_hdViewportAfterRender[3] = static_cast<GLint>(stats.lastViewport[3]);
                char cdiag[640];
                // THE FRAME'S THREE COSTS.  See the comment at the top of the
                // loop: the frame rate is a phase measurement and the CPU is
                // flat, so the only way to know what the frame waits on is to
                // time the three things it can wait on.  The numbers are the
                // PREVIOUS iteration's, because this line is written before
                // the swap it reports.
                unsigned long long tt = 0;
                unsigned long long tr = 0;
                unsigned long long ts = 0;
                unsigned long long tp = 0;
                unsigned long long inputMs = 0;
                unsigned long long preRenderMs = 0;
                unsigned long long postRenderMs = 0;
                unsigned long long jni = 0;
                unsigned long long jnitex = 0;
                unsigned long long jnistr = 0;
                unsigned long long jnifile = 0;
                unsigned long long jnioth = 0;
                unsigned long long fs = 0;
                unsigned long long fsr = 0;
                unsigned long long fshit = 0;
                unsigned long long fsmiss = 0;
                if (havePrevTiming) {
                    const uint64_t freq = armGetSystemTickFreq();
                    if (freq != 0) {
                        tt = (unsigned long long)((prevSwapTick - prevTopTick) *
                                                  1000ULL / freq);
                        tr = (unsigned long long)((prevRenderTick - prevRenderStartTick) *
                                                  1000ULL / freq);
                        ts = (unsigned long long)((prevSwapTick - prevSwapStartTick) *
                                                  1000ULL / freq);
                        const uint64_t preTicks = prevRenderStartTick - prevTopTick;
                        const uint64_t postTicks = prevSwapStartTick - prevRenderTick;
                        tp = (preTicks + postTicks) * 1000ULL / freq;
                        inputMs = prevInputTicks * 1000ULL / freq;
                        preRenderMs = preTicks * 1000ULL / freq;
                        postRenderMs = postTicks * 1000ULL / freq;
                        jni = (unsigned long long)(prevJniTick * 1000ULL / freq);
                        jnitex = (unsigned long long)(prevJniTexTick * 1000ULL / freq);
                        jnistr = (unsigned long long)(prevJniStrTick * 1000ULL / freq);
                        jnifile = (unsigned long long)(prevJniFileTick * 1000ULL / freq);
                        jnioth = (unsigned long long)(prevJniOtherTick * 1000ULL / freq);
                        fs = (unsigned long long)(prevFsTick * 1000ULL / freq);
                        fsr = (unsigned long long)(prevFsResolveTick * 1000ULL / freq);
                    }
                    fshit = prevFsHit;
                    fsmiss = prevFsMiss;
                }
                // THE FMOD SHIM'S STATE, read once per census line.
                const rr3::FmodShimStats fmodStats = rr3::fmodShimStats();
                const rr3::FmodAudioStubStats audioStats = rr3::fmodAudioStubStats();
                std::snprintf(
                    cdiag, sizeof(cdiag),
                    "frame=%llu lights=%llu race=%llu fmst=0x%llx snd=%llu str=%llu ch=%llu osq=%llu osr=%llu rrate=%d ast=0x%llx arate=%u ach=%u pcm_enq=%u pcm_bytes=%u fmt=%u/%u/%u fmrt=%u census bound=%d viewport=%d,%d,%d,%d"
                    " scene=fbo=%u size=%ux%u binds=%u changes=%u vpChanges=%u"
                    " draws=%u arr=%u"
                    " tt=%llu tr=%llu ts=%llu tp=%llu timing=2"
                    " jni=%llu jnitex=%llu jnistr=%llu jnifile=%llu jnioth=%llu"
                    " fs=%llu fsr=%llu fshit=%llu fsmiss=%llu"
                    " gui=%llu twosq=%llu input_ms=%llu pre_ms=%llu post_ms=%llu",
                    static_cast<unsigned long long>(frames),
                    // THE RACE NUMBERS AND THE FMOD STATE COME FIRST, ON
                    // PURPOSE.  The log file is written by two threads into
                    // one file, so a line can be SPLIT: the head keeps its
                    // "phase=..." prefix and the tail loses it.  The fields
                    // at the END of a line are the ones a split can
                    // separate from their line, so the numbers the census
                    // reads are at the HEAD, where a split cannot take
                    // them away.
                    static_cast<unsigned long long>(rr3::guestStartLightsOpens()),
                    static_cast<unsigned long long>(rr3::guestRaceScreenOpens()),
                    // THE FMOD SHIM'S OWN STATE.  The shim's self-test used
                    // to log a FAILING value into the log where nobody read
                    // it (bits=0xf1f, expected=0xfff): the guest could not
                    // create a sound or a DSP at all, and the port's own
                    // instrument said so.  It is in the census now.
                    static_cast<unsigned long long>(fmodStats.selfTestBits),
                    static_cast<unsigned long long>(fmodStats.soundCreates),
                    static_cast<unsigned long long>(fmodStats.streamCreates),
                    static_cast<unsigned long long>(fmodStats.channelsStarted),
                    // THE OPENSTATE GATE, COUNTED.  osq is every question the
                    // guest asked the shim about a sound's state; osr is
                    // every question that was answered READY.  THE NUMBER
                    // THAT MATTERS IS osr: every one of those is a sound the
                    // guest was told it may start, and every one of those
                    // used to be ZERO because the shim answered 3 instead
                    // of 0 (libRealRacing3.so 0xc0568c).
                    static_cast<unsigned long long>(fmodStats.openStateQueries),
                    static_cast<unsigned long long>(fmodStats.openStateReady),
                    static_cast<int>(fmodStats.requestedRate),
                    // THE AUDIO DEVICE'S OWN SELF-TEST.  It used to live in a
                    // boot log line ("FMOD audio stub selftest=...") that
                    // nobody read, which is how a device with no volume
                    // interface and two missing IIDs survived for the whole
                    // life of the port.  The number is in the census now.
                    static_cast<unsigned long long>(audioStats.selfTestBits),
                    static_cast<unsigned int>(audioStats.deviceSampleRate),
                    static_cast<unsigned int>(audioStats.deviceChannels),
                    // THE P1 NUMBERS: what the guest enqueued into the audio
                    // device, and the format it asked for.  With the FMOD
                    // lever on (fmrt=1) this is the guest's OWN FMOD's
                    // output -- the answer to "can the guest make sound".
                    static_cast<unsigned int>(audioStats.pcmEnqueues),
                    static_cast<unsigned int>(audioStats.pcmBytes),
                    static_cast<unsigned int>(audioStats.formatRate),
                    static_cast<unsigned int>(audioStats.formatChannels),
                    static_cast<unsigned int>(audioStats.formatBits),
                    // AND WHICH FMOD IS IN USE: 0 = the port's shim (every
                    // released build), 1 = the guest's own libfmodex.so.
                    static_cast<unsigned int>(rr3::guestFmodUsesRealLibrary() ? 1 : 0),
                    static_cast<int>(g_hdBoundAfterRender),
                    static_cast<int>(g_hdViewportAfterRender[0]),
                    static_cast<int>(g_hdViewportAfterRender[1]),
                    static_cast<int>(g_hdViewportAfterRender[2]),
                    static_cast<int>(g_hdViewportAfterRender[3]),
                    // THE TWO RACE NUMBERS COME FIRST, ON PURPOSE.  The log
                    // file is written by two threads into one file, so a
                    // line can be SPLIT: the head keeps its "phase=..."
                    // prefix and the tail loses it.  MEASURED: exactly one
                    // spliced census line per round, in every archive.  The
                    // fields at the END of a line are the ones a split can
                    // separate from their line, so the two numbers the
                    // census reads are at the HEAD, where a split cannot
                    // take them away.
                    stats.lastNonZeroFramebuffer, stats.lastNonZeroFboWidth,
                    stats.lastNonZeroFboHeight, stats.bindFramebuffer,
                    stats.fboBindChanges, stats.viewportChanges,
                    stats.drawElements, stats.drawArrays,
                    tt, tr, ts, tp,
                    jni, jnitex, jnistr, jnifile, jnioth,
                    fs, fsr, fshit, fsmiss,
                    // THE CENSUS'S COUNTERS, read by the round's census instead
                    // of a regex over this log's text (docs/OPEN-ISSUES.md 9.37).
                    static_cast<unsigned long long>(rr3::guestGuiLayoutOpens()),
                    static_cast<unsigned long long>(rr3::guestGuiTwosquareOpens()),
                    inputMs, preRenderMs, postRenderMs);
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    "guest-frame-census", 249, 0, cdiag);
                // Separate record: the frame census is already close to its line limit.
                // Sample on a frame clock, never per enqueue or per FBO change.
                static unsigned audioLines = 0;
                const unsigned audioPeriod = s_census < 1200 ? 60u : 300u;
                if (gfxPerCallLog() && s_census % audioPeriod == 1u && audioLines < 65u) {
                    ++audioLines;
                    char audio[416];
                    if (audioLines == 65u) {
                        std::snprintf(audio, sizeof(audio), "budget exhausted");
                    } else {
                        const auto device = rr3::fmodAudioOutputStats();
                        const auto freq = armGetSystemTickFreq();
                        const auto tick = armGetSystemTick();
                        const auto ms = freq ? tick / freq * 1000 + (tick % freq) * 1000 / freq : 0;
                        std::snprintf(audio, sizeof(audio),
                            "frame=%llu pulls=%llu wav=%llu mp3=%llu mix=%llu mixnz=%llu pcm=%llu nonzero=%llu "
                            "submitted=%llu released=%llu drops=%llu error=%llu ms=%llu released_frames=%llu end",
                            static_cast<unsigned long long>(frames),
                            static_cast<unsigned long long>(fmodStats.pcmReadCalls),
                            static_cast<unsigned long long>(fmodStats.wavLoads),
                            static_cast<unsigned long long>(fmodStats.mp3Loads),
                            static_cast<unsigned long long>(fmodStats.mixedFrames),
                            static_cast<unsigned long long>(fmodStats.mixNonzeroFrames),
                            static_cast<unsigned long long>(audioStats.pcmBytes),
                            static_cast<unsigned long long>(audioStats.outNonzeroBuffers),
                            static_cast<unsigned long long>(audioStats.outSubmitted),
                            static_cast<unsigned long long>(audioStats.outReleased),
                            static_cast<unsigned long long>(audioStats.outDrops),
                            static_cast<unsigned long long>(audioStats.outLastError),
                            static_cast<unsigned long long>(ms),
                            static_cast<unsigned long long>(device.releasedFrames));
                        char drops[224];
                        std::snprintf(drops, sizeof(drops),
                            "frame=%llu budget=%u slot=%u lock=%u inactive=%u invalid=%u external=%u cancelled_frames=%llu end",
                            static_cast<unsigned long long>(frames), device.rejectBudget, device.rejectSlot,
                            device.rejectLock, device.rejectInactive, device.rejectInvalid, device.rejectExternal,
                            static_cast<unsigned long long>(device.cancelledFrames));
                        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "audio-refusals", audioLines, 0, drops);
                    }
                    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                        "audio-pipeline", audioLines, 0, audio);
                }
            }
        }
        // THE BLIT MAY ONLY RUN WHEN THE GUEST REALLY DREW INTO THE TARGET.
        //
        // MEASURED 2026-11-01 (q76, q78): the port's blit copied its target
        // into the window every frame.  When the guest had drawn into the
        // WINDOW instead -- which is what it does whenever the target is not
        // the framebuffer it composites into -- that copy WIPED the picture
        // the player was looking at, and the screen went flat: one colour,
        // rgba(0,0,0,0), every frame, while the guest was provably alive
        // and drawing (the event card's two labels were laid out and drawn
        // with ink in the very same frames).
        //
        // So the blit is now conditional on the guest having drawn INTO THE
        // TARGET this frame.  When it has not, the window is left exactly as
        // the guest drew it, and the log says so.
        {
            const GuestViewGlStats stats = guestViewGlStats();
            const bool guestDrewIntoTarget =
                stats.drawsIntoOffscreenTarget != g_hdLastDrawsIntoTarget;
            g_hdLastDrawsIntoTarget = stats.drawsIntoOffscreenTarget;
            if (!hdTargetActive()) {
                // No target: the guest draws into the window itself.
            } else if (guestDrewIntoTarget) {
                hdTargetBlit(1280, 720);
                // The blit's own error code.  Only in the offscreen path,
                // because glGetError CLEARS the flag and the 720p path must
                // not have the guest's errors eaten by the port.
                g_hdErrorAfterBlit = static_cast<GLint>(glGetError());
            } else {
                static unsigned s_skipped = 0;
                ++s_skipped;
                if (s_skipped <= 4 || (s_skipped % 600u) == 0u) {
                    char bdiag[192];
                    std::snprintf(
                        bdiag, sizeof(bdiag),
                        "frame=%llu blit SKIPPED: the guest drew nothing into the "
                        "target (drawsIntoTarget=%u) so the window was left as "
                        "the guest drew it (skip #%u)",
                        static_cast<unsigned long long>(frames),
                        stats.drawsIntoOffscreenTarget, s_skipped);
                    appendGuestBootLine(
                        "sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "hd-blit-skipped", 249, 0, bdiag);
                }
            }
        }
        }
        if (frames < 3) {
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "wedge: step=render-cap-removed f=0", 284, 0);
        }
        g_samplerPhase.store(kSamplerPhasePostGuest, std::memory_order_relaxed);
        if (straddleOpen) {
            char diag[768];
            formatRenderCallStraddle(diag, sizeof(diag), "post", renderTarget,
                                     jniEnvironment, activityObject, 2, 0);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "render-call-post", 285,
                static_cast<unsigned long long>(threadGetCurHandle()), diag);
        }
        if (frames < 3) {
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "wedge: step=after-render-jni f=0", 283, 0);
        }

        // Re-assert splash-exit flags each frame. Do NOT force frameState 閿?
        // let the guest run its natural warmup閳姱plash閳姦enu sequence.
        //
        // GUARDED BY THE SAME SWITCH, 2026-10-04. This block used to be
        // unconditional while RR3_FORCE_SPLASH_FLAGS only covered the one-shot
        // write before the first render -- so turning the switch "off" changed
        // nothing about the per-frame behaviour, which is why the A/B that
        // introduced it read as a null result.
        //
        // It is also wrong on its own terms. 0x12aeddc shows the guest clears
        // renderer[0x1f5a9] itself once it has consumed it; re-arming a
        // one-shot every 16 ms re-enters the menu transition 60x a second and
        // never lets the guest leave it.
        if (RR3_FORCE_SPLASH_FLAGS) {
            const GuestActivitySnapshot snapNow =
                readGuestActivitySnapshot(renderTarget);
            if (snapNow.valid) {
                if (snapNow.renderer != 0 &&
                    snapNow.renderer > 0x100000000ULL) {
                    volatile uint8_t* r = reinterpret_cast<volatile uint8_t*>(
                        snapNow.renderer);
                    bool changed = false;
                    if (r[0x1f5a9] == 0) { r[0x1f5a9] = 1; changed = true; }
                    if (r[0x1f5ab] == 0) { r[0x1f5ab] = 1; changed = true; }
                    if (r[0x1f5ac] == 0) { r[0x1f5ac] = 1; changed = true; }
                    if (r[0x120] == 0) { r[0x120] = 1; changed = true; }
                    if (changed && frames < 5) {
                        appendGuestBootLine(
                            "sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "reassert-splash-flags", frames,
                            (static_cast<unsigned long long>(r[0x1f5a9]) << 24) |
                            (static_cast<unsigned long long>(r[0x1f5ab]) << 16) |
                            (static_cast<unsigned long long>(r[0x1f5ac]) << 8) |
                            static_cast<unsigned long long>(r[0x120]));
                    }
                }
            }
        }

        // Fire CloudcellResume at several frames after hideSplash so it
        // lands after cloudcell Constructor completes (which happens async).
        // ELF 0x1cf2ad8; delta from onViewRenderJNI (ELF 0x12B3614) = +0xA3F4C4.
        if (frames == 10 || frames == 20 || frames == 30 ||
            frames == 50 || frames == 80) {
            constexpr uint64_t kCloudcellResumeDelta = 0x00A3F4C4ULL;
            using CloudcellResumeFn = void (*)(void*, void*);
            const uintptr_t cloudcellResume = renderTarget + kCloudcellResumeDelta;
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "call-cloudcell-resume", 93,
                (static_cast<unsigned long long>(frames) << 32) |
                (cloudcellResume & 0xFFFFFFFFULL));
            reinterpret_cast<CloudcellResumeFn>(cloudcellResume)(
                jniEnvironment, activityObject);
        }

        if (frames == 0 || frames % 600 == 0 || gfxPerCallLog()) {
            const uint32_t glError = static_cast<uint32_t>(glGetError());
            if (glError != 0 && glError != lastGlError) {
                lastGlError = glError;
                if (progressPath != nullptr) {
                    writeGuestBootProgressNoSync(progressPath, "frame-loop-gl-error",
                                                 73, glError);
                }
            }
        }
        if (frames <= 120 ? (frames % 30 == 0) : (frames % 300 == 0)) {
            if (progressPath != nullptr && (gfxPerCallLog() || frames < 15)) {
                if (frames <= 120) {
                    writeGuestBootProgress(progressPath, "frame-loop-heartbeat",
                                           74, frames);
                } else {
                    writeGuestBootProgressNoSync(progressPath, "frame-loop-heartbeat",
                                                 74, frames);
                }
            }
        }
        if ((frames <= 120 || gfxPerCallLog()) ? (frames % 30 == 0)
                                               : (frames % 300 == 0)) {
            writeGuestViewState(progressPath, renderTarget,
                                static_cast<unsigned long long>(77 + frames / 30));
        }

        // ---- PRESENT THE GUEST'S FBO ---------------------------------------
        //
        // eglSwapBuffers presents the DEFAULT framebuffer. The guest does not
        // draw into it: gui16 logged
        //     bindFramebuffer target=0x8ca9 fbo=0 status=0x0
        //     bindFramebuffer target=0x8d40 fbo=1 status=0x8cd5   (0x8CD5 =
        //                                                         FRAMEBUFFER_COMPLETE)
        //     bindFramebuffer target=0x8d40 fbo=2 status=0x8cd5
        //     bindFramebuffer target=0x8d40 fbo=3 status=0x8cd5
        //     ... guest-activity: fbo=26/0   (26 binds, 0 completeness checks)
        // so it renders offscreen and leaves an FBO bound. Nothing ever blits
        // that to fb0, which is exactly what the full-buffer readback shows:
        //     EARLY frame 30   lit=0 of 921600
        //     LATE  frame 3000 lit=0 of 921600
        // with viewport=0,0,1280,720 and scissor=0,0,1280,720 both confirmed
        // full-screen, so nothing is being clipped. Everything else about the
        // frame is healthy -- 128 mmaps, 78 opens, 95 programs, 191 compressed
        // textures, 6 drawArrays. The pixels exist; they are in a framebuffer
        // nobody presents.
        //
        // Acceptance, fixed before running:
        //   lit > 0   -> this was it, and the game is on screen
        //   lit == 0  -> the guest blits through a path we do not observe, or
        //                renders nothing at all, and the FBO is not the cause
        //
        // Guarded on the backend: with backend=null glBlitFramebuffer is a
        // counted no-op and lastBoundFramebuffer stays 0, so this is inert on
        // the historical path and cannot change that behaviour.
        //
        // ES3 entry point, resolved by hand. The port compiles against
        // <GLES2/gl2.h>, which has no glBlitFramebuffer / GL_*_FRAMEBUFFER, and
        // pulling in <GLES3/gl3.h> alongside it is a header-conflict fight for
        // two enum values. eglGetProcAddress already proved it hands back real
        // pointers on this Mesa (gui4 resolved eglGetPlatformDisplay through
        // it), so ask for it the same way and skip the blit if it is absent.
        if (!gfxNullActive() && guestViewGlStats().lastBoundFramebuffer != 0) {
            using PFNBlit = void (*)(GLint, GLint, GLint, GLint,
                                     GLint, GLint, GLint, GLint,
                                     GLbitfield, GLenum);
            static constexpr GLenum kReadFramebuffer = 0x8CA8;
            static constexpr GLenum kDrawFramebuffer = 0x8CA9;
            static PFNBlit blit = nullptr;
            static bool blitResolved = false;
            if (!blitResolved) {
                blitResolved = true;
                blit = reinterpret_cast<PFNBlit>(
                    eglGetProcAddress("glBlitFramebuffer"));
                if (blit == nullptr) {
                    appendGuestBootLine(
                        "sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "fbo-present: glBlitFramebuffer unavailable, skipping",
                        249, 0);
                }
            }
            if (blit != nullptr) {
                // The guest rendered into ITS OWN framebuffer, whose size is
                // the view size the port told it (onViewChangedJNI).  The
                // blit puts that on the device screen, so when the view is
                // larger than the screen it is a DOWNSCALE -- which is also
                // where the supersampling for the 3D scene comes from.
                // The view is FIT into the output, not stretched into it.  A
                // view whose aspect ratio differs from the screen's keeps its
                // own ratio and the leftover space stays black: a 4:3 view on
                // a 16:9 screen becomes 960x720 centred between two
                // pillarbox bars, and a circle stays a circle.  The SAME
                // rectangle is what the touch mapping uses (gfxPresentRect),
                // so a tap lands where the player sees the button.
                //
                // The bars have to be cleared or the previous frame's image
                // shows through them.
                //
                // glClear is affected by the scissor test but NOT by the
                // viewport, and a blit is clipped by the scissor test too,
                // so the scissor test is turned off for the clear and the
                // blit and then put back.  The guest's scissor BOX is never
                // touched and its viewport is never touched at all: the
                // viewport is context state, not framebuffer state, so
                // changing it without putting it back would change how the
                // guest renders into its own FBO on the next frame.
                const int viewWidth = gfxViewWidth();
                const int viewHeight = gfxViewHeight();
                const GfxPresentRect target = gfxPresentRect(1280, 720);
                const bool fullScreen =
                    target.width == 1280 && target.height == 720;
                const GLuint presentFbo = guestViewGlStats().lastBoundFramebuffer;
                // WHAT THE PRESENT PATH IS ACTUALLY DOING.
                //
                // MEASURED 2026-11-01 (q76): the present path takes its source
                // from the guest's LAST bound framebuffer.  The guest binds
                // framebuffers every frame -- the fbo-bind log used to say
                // otherwise, but that log compared a value with itself and
                // only ever recorded the first four binds -- so
                // lastBoundFramebuffer is the framebuffer the guest bound LAST,
                // which is the one it presented into.  If that is 0, this
                // blit is a no-op and the picture on screen came from the
                // guest's own draw into the default framebuffer.
                //
                // The guest's SCENE target is a different framebuffer: the
                // last NON-ZERO one, whose size is what a scaled present
                // would have to read.
                //
                // Logged when either changes, and on a slow tick, so the
                // shape of the frame is visible without a line per frame.
                {
                    const GuestViewGlStats stats = guestViewGlStats();
                    static GLuint s_lastPresentFbo = 0xFFFFFFFFu;
                    static GLuint s_lastSceneFbo = 0xFFFFFFFFu;
                    static unsigned s_tick = 0;
                    ++s_tick;
                    const bool interesting =
                        (presentFbo != s_lastPresentFbo) ||
                        (stats.lastNonZeroFramebuffer != s_lastSceneFbo) ||
                        (gfxPerCallLog() && (s_tick % 60u == 1u));
                    if (interesting) {
                        s_lastPresentFbo = presentFbo;
                        s_lastSceneFbo = stats.lastNonZeroFramebuffer;
                        const GLenum pErr = gfxPerCallLog() ? glGetError() : GL_NO_ERROR;
                        char pdiag[288];
                        std::snprintf(
                            pdiag, sizeof(pdiag),
                            "present source=fbo=%u scene=fbo=%u sceneSize=%ux%u"
                            " view=%dx%d target=%d,%d %dx%d full=%d"
                            " binds=%u changes=%u vpChanges=%u err=0x%x",
                            presentFbo, stats.lastNonZeroFramebuffer,
                            stats.lastNonZeroFboWidth, stats.lastNonZeroFboHeight,
                            viewWidth, viewHeight, target.x, target.y,
                            target.width, target.height, fullScreen ? 1 : 0,
                            stats.bindFramebuffer, stats.fboBindChanges,
                            stats.viewportChanges, pErr);
                        appendGuestBootLine(
                            "sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "present-path", 249, 0, pdiag);
                    }
                }
                const GLboolean scissorTest = glIsEnabled(GL_SCISSOR_TEST);
                GLfloat clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                // THE PORT'S OWN BINDS.  Without this the tracer would
                // redirect the present's "bind the default framebuffer" into
                // the offscreen target and the present would scale the
                // target into the target.
                guestViewSetHostBinding(true);
                glBindFramebuffer(kReadFramebuffer, presentFbo);
                glBindFramebuffer(kDrawFramebuffer, 0);
                // Even a fullscreen blit is clipped by the last guest scissor.
                if (scissorTest) {
                    glDisable(GL_SCISSOR_TEST);
                }
                if (!fullScreen) {
                    glGetFloatv(GL_COLOR_CLEAR_VALUE, clearColor);
                    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                    glClear(GL_COLOR_BUFFER_BIT);
                }
                blit(0, 0, viewWidth, viewHeight,
                     target.x, target.y, target.x + target.width,
                     target.y + target.height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
                if (!fullScreen) {
                    glClearColor(clearColor[0], clearColor[1], clearColor[2],
                                 clearColor[3]);
                }
                if (scissorTest) {
                    glEnable(GL_SCISSOR_TEST);
                }
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                guestViewSetHostBinding(false);
            }
        }

        // THE CAPTURE IS HERE, AFTER THE PRESENT, ON PURPOSE.
        //
        // The readback samples the CURRENTLY BOUND framebuffer.  Before the
        // present that is the guest's own FBO, and with a 2048x1536 view a
        // 1280x720 readback of it is a CROP of the guest's picture, not the
        // picture on the screen.  A capture that cannot see the present path
        // cannot answer "is the letterbox right?".
        //
        // After the blit the default framebuffer is bound and holds exactly
        // what the player sees: the 4:3 content in the middle of the 16:9
        // screen, with the pillarbox bars on both sides.

        if (!gfxNullActive()) {
            // THE SCHEDULE IS DENSE WHERE THE EXPERIMENT IS.
            //
            // It used to be: 30, 120, 300, 600, 1000, 1200, 1350, 1500,
            // 1650, 3000, 7000, 11000, ... -- dense early, sparse later,
            // and it is a ONE-SHOT list, so a run that ends at 6600 frames
            // never gets past 3000. That is exactly the region the touch
            // script works in (the clicks run from frame 1400 to 4400), so
            // the pictures that would show whether a click did anything
            // were never taken.
            //
            // The PNG encode costs about eight seconds under a software
            // renderer, so the captures also SLOW THE GUEST DOWN; a capture
            // every 150 frames is the compromise that still puts a picture
            // within a couple of seconds after every click.
            //
            // IT IS COMPUTED, NOT WRITTEN OUT, AND THAT IS THE POINT.
            //
            // The written-out list stopped at frame 6900. The touch script,
            // however, was still working at frame 9645 (the click that opened
            // the F1 Academy quest page) and the race was reached at frame
            // 13051 -- so the run produced 45 pictures and then went BLIND
            // exactly where the experiment needed to look. A run that cannot
            // see the frame it has to explain is a blind run, and "the
            // instrument did not cover the interesting part" reads exactly
            // like "the thing did not happen".
            //
            // The first five frames keep their historical values so that
            // archives before and after this change can be compared on the
            // same labels, and from frame 1200 the capture is every 200
            // frames out to 12000 -- which covers the whole front end, the
            // daily reward, the event picker, the quest page, the car select
            // screen and the race itself.
            // THE GLOVE LOOP: CLICK WHAT THE GUEST POINTS AT.
            //
            // The touch script named pixel coordinates, and the guest moved
            // them: the daily-rewards calendar's orange COLLECT word was at
            // x 373..533 on 2026-10-27, at x 565..725 on 2026-10-29 and at
            // x 720..940 on 2026-10-30, because the calendar lays the word
            // over the middle column of a day grid whose width depends on
            // the month.  A hard-coded point cannot survive that, and the
            // guest sat in that modal for a whole run on both days after
            // the first.
            //
            // The guest draws a RED GLOVE on the control it wants pressed,
            // so the coordinate does not have to be KNOWN -- it can be
            // READ from the picture the guest just drew.  The port already
            // has the pixels (it reads them back for the PNG capture), and
            // this runs on the frame-loop thread, right after the guest
            // rendered, so the glove is where the guest wants it NOW.
            //
            // A colour mask alone cannot tell the glove from a red car, so
            // the detector differences two consecutive readbacks and looks
            // for a saturated red cluster that MOVED: the glove animates, a
            // car does not.
            //
            // IT IS BOUNDED: the readback is 3.5 MiB and the scan is a
            // million pixels, so it runs every 30 frames, not every frame.
            // The glove is pressed for a second or two, so 30 frames is
            // well inside its lifetime.
            //
            // uiauto=0 stops inferred presses while leaving explicitly
            // requested named controls and actual player input available.
            {
                static unsigned char* glovePrev = nullptr;
                static unsigned char* gloveCur = nullptr;
                static size_t gloveBytes = 0;
                static unsigned s_gloveAt = 0;
                // THE TAP STATE MACHINE.  A tap is down-then-up in DIFFERENT
                // frames; see include/rr3/ui_tap.hpp for the measurement that
                // makes that non-negotiable.
                static rr3::ui::Tapper tapper;
                // The candidates already tried since the screen last CHANGED.
                // A press that changes nothing must not be repeated forever,
                // and a press that DID change the screen clears the list.
                struct Tried {
                    rr3::ui::TargetKind kind;
                    int x;
                    int y;
                    int attempts;
                };
                static Tried s_tried[8];
                static int s_triedCount = 0;
                static bool s_waitingFeedback = false;
                static int s_maxChanged = 0;
                static unsigned long long s_pressFrame = 0;
                static rr3::ui::Target s_pressed;
                const unsigned kGloveEvery = 30u;
                // A TAP IN FLIGHT IS ALWAYS RELEASED -- also on the frames
                // when no readback happens.
                tapper.service(jniEnvironment, activityObject, frames);
                // NOT BEFORE FRAME 30.
                //
                // MEASURED 2026-10-30: the first version of this ran its
                // readback on the FIRST frame, and the run froze at frame 3
                // (and then at frame 16 in the next attempt) with the guest
                // log stopping mid-download and the emulator spinning at
                // half a core.  The port's own readback -- the same
                // glReadPixels of the same buffer -- is first done at frame
                // 30 and has never failed: archive q21 has 61 successful
                // readbacks, all of them from frame 30 onwards, and every
                // one reports "lit=921600 of 921600", i.e. a complete
                // picture.
                //
                // So the readback itself is fine, but EARLY it is not: the
                // guest has not rendered anything yet, and reading the
                // back buffer then does not return, it waits.  A diagnostic
                // that hangs the thing it measures is worse than no
                // diagnostic at all.
                //
                // The same schedule the port's own capture uses, so the two
                // readbacks cannot disagree about what the screen looks
                // like.
                const bool autoPress = gfxUiAutoPressEnabled();
                const rr3::RaceStateSample& raceNow = rr3::raceStateSample();
                const rr3::RaceMetricsValueSample& metricsNow =
                    rr3::raceMetricsValueSample();
                const bool racingNow =
                    raceNow.metricsCount > 0 || raceNow.activeIndex >= 0 ||
                    (metricsNow.ok && metricsNow.vptrOk);
                const unsigned pollEvery = racingNow ? 120u : kGloveEvery;
                bool inspectUi = false;
                if (!gfxNullActive() && frames >= 30u &&
                    frames - s_gloveAt >= pollEvery) {
                    s_gloveAt = frames;
                    inspectUi = autoPress || s_waitingFeedback ||
                                rr3::uiControlNextRequest(nullptr);
                }
                if (inspectUi) {
                    // The detector reads the SAME buffer the capture reads,
                    // and that buffer is the VIEW: at a 2048x1152 view a
                    // fixed 1280x720 readback is the bottom left corner, and
                    // the detector would hunt for the guest's red glove in a
                    // crop of the screen (measured 2026-10-31, archive
                    // 20261031-004255-eden-rr3-q28-hd-screen-only).
                    const int viewW = gfxViewWidth();
                    const int viewH = gfxViewHeight();
                    const size_t bytes =
                        static_cast<size_t>(viewW) * viewH * 4;
                    if (bytes == 0) {
                        // nothing to read
                    } else if (gloveCur == nullptr || gloveBytes != bytes) {
                        std::free(gloveCur);
                        std::free(glovePrev);
                        gloveCur = static_cast<unsigned char*>(std::malloc(bytes));
                        glovePrev = static_cast<unsigned char*>(std::malloc(bytes));
                        gloveBytes = bytes;
                    }
                    if (gloveCur != nullptr && glovePrev != nullptr) {
                        std::memcpy(glovePrev, gloveCur, bytes);
                        std::memset(gloveCur, 0, bytes);
                        glPixelStorei(GL_PACK_ALIGNMENT, 1);
                        glReadPixels(0, 0, viewW, viewH, GL_RGBA, GL_UNSIGNED_BYTE,
                                     gloveCur);
                        int changed = 0;
                        rr3::ui::TargetList targets =
                            rr3::ui::findTargets(gloveCur, glovePrev, viewW, viewH,
                                                 &changed);
                        // NEVER CLICK WHILE THE GUEST IS RACING.
                        //
                        // A click in a race IS A STEER, and the guest's cars
                        // are red, so a false detection there throws the car
                        // off the track.  The race is recognised by the
                        // guest's OWN bookkeeping: it allocates a
                        // RuleSet_RaceMetrics when a race starts, so a
                        // non-zero result means there is a race to drive and
                        // no menu to click.
                        //
                        // MEASURED 2026-10-30: the screen's change rate
                        // separates the two situations as well -- the
                        // front end is quiet (0.34..0.43 % of the pixels
                        // change between two frames) while the race screen
                        // never drops below 57 % -- but the race state is
                        // the DIRECT signal, so it is the one used.
                        // NEVER CLICK WHILE THE GUEST IS RACING -- but do
                        // NOT ask the guest's memory to find out.
                        //
                        // MEASURED 2026-10-30: the first version of this
                        // called raceStateResolveRuleSetRaceMetrics() here,
                        // and the run froze at frame 3 with the emulator
                        // logging "Unmapped Read64 @ 0x0000000000000028"
                        // over and over: the resolver walks the guest's
                        // GameMode chain, and calling it from the frame
                        // loop touches memory the guest owns.
                        //
                        // THE SCREEN SAYS IT, AND IT IS FREE.
                        //
                        // The front end is a still picture and the track is
                        // a moving one, and the port already counts the
                        // pixels that changed between the two readbacks it
                        // makes: the "screenChanged" number below.
                        //
                        // MEASURED over the q21 archive's captured frames:
                        //   the front end changes 0.34 .. 0.43 % of its
                        //   pixels between two frames,
                        //   the race screen never drops below 57 %.
                        //
                        // So a screen that changed by more than 20 % is a
                        // screen in motion, and a click on a moving screen
                        // is a STEER.  The glove is only pressed on a still
                        // one.
                        // NEVER CLICK WHILE THE GUEST IS RACING.
                        //
                        // A click in a race IS A STEER, and the guest's cars
                        // are red, so a false detection there throws the car
                        // off the track.
                        //
                        // THE RACE IS RECOGNISED BY THE GUEST'S OWN
                        // BOOKKEEPING, NOT BY THE PICTURE.  The guest
                        // allocates a RuleSet_RaceMetrics when a race starts
                        // and the port's race-state probe finds it.  The
                        // probe is pumped by the INPUT PUMP, on this same
                        // thread and once per frame, so the sample is at most
                        // one frame old -- and reading the probe's cached
                        // sample touches no guest memory at all, which is why
                        // it is safe here (the on-demand resolver
                        // raceStateResolveRuleSetRaceMetrics() is NOT, and
                        // calling it from the frame loop froze q23 and q24).
                        //
                        // THE CHANGE RATE IS NOT THE SIGNAL, AND MEASURED IT
                        // CANNOT BE.  The car-select screen changes 68..71 %
                        // of its pixels between two captures -- it is a 3D
                        // scene with a turning car -- and a race screen never
                        // drops below 57 %.  The two ranges OVERLAP
                        // COMPLETELY, so no rate threshold can tell them
                        // apart.  The first version of this used a 20 %
                        // threshold, and the consequence was measured: the
                        // port reached the car-select screen in 900 frames
                        // and then pressed NOTHING for the next 4300, because
                        // a turning car looks exactly like a race.
                        const rr3::RaceStateSample& race = rr3::raceStateSample();
                        //
                        // WHICH PROBE ANSWERS "IS THE GUEST RACING?".
                        //
                        // The race-state probe finds the guest's
                        // RuleSet_RaceMetrics by WALKING the guest's
                        // writable segments; the race-metrics probe
                        // finds the SAME object by RESOLVING it through
                        // the guest's own ruleset map and checks its
                        // vptr against the class.
                        //
                        // MEASURED 2026-11-02 (q107): in the same
                        // round the race-state probe said
                        // `metrics=0` while the race-metrics probe
                        // said `ok=1 vptrOk=1` for the very same
                        // object -- and the guest was IN a race then
                        // (`start lights 13`, `race screen 19`).
                        //
                        // So the guard was asking the probe that could
                        // not answer, and it answered "not racing",
                        // and the port clicked the race HUD.
                        //
                        // The race-metrics probe is pumped by the input
                        // pump on this same thread, once per frame, so
                        // its sample is at most one frame old and
                        // reading it here touches no guest memory.
                        const rr3::RaceMetricsValueSample& metrics =
                            rr3::raceMetricsValueSample();
                        const bool guestRacing =
                            race.metricsCount > 0 || race.activeIndex >= 0 ||
                            (metrics.ok && metrics.vptrOk);
                        // The change rate is still REPORTED, because it says
                        // whether the screen is in motion, but it no longer
                        // decides anything: a turning car on the car-select
                        // screen changes as much as a race does.
                        const bool screenMoving =
                            static_cast<size_t>(changed) >
                                (static_cast<size_t>(viewW) * viewH) / 5;

                        // A QUIET SCREEN.  A live race changes 57..100 %
                        // of its pixels between two readbacks (measured
                        // 2026-10-30), so a quiet screen during a race is
                        // a MODAL DIALOGUE covering the scene -- the
                        // guest's own tutorial panel is a static overlay
                        // whose only moving parts are the glove's
                        // animation and a small spinner.
                        const size_t gloveScreenPixels =
                            static_cast<size_t>(viewW) * viewH;
                        const bool screenQuiet =
                            gloveScreenPixels != 0 &&
                            static_cast<size_t>(changed) * 20 < gloveScreenPixels;

                        // AND AN ACCENT-COLOURED CONTROL ON IT.  Orange
                        // and yellow are the guest's own convention for
                        // a PRIMARY ACTION; the thing that
                        // false-positives in a race is a RED car, and a
                        // red car is in neither band.
                        bool screenAccent = false;
                        for (int i = 0; i < targets.count; ++i) {
                            const rr3::ui::TargetKind k = targets.items[i].kind;
                            if (k == rr3::ui::TargetKind::OrangeButton ||
                                k == rr3::ui::TargetKind::YellowButton) {
                                screenAccent = true;
                                break;
                            }
                        }

                        // THE FEEDBACK LOOP.
                        //
                        // A press that changes nothing leaves its own control
                        // exactly where it was; a press that worked does not.
                        // That is what lets the port try MORE THAN ONE
                        // candidate instead of hammering the same one for
                        // the whole run -- which is what q25 did, 144 times.
                        bool pressedStillThere = false;
                        if (s_waitingFeedback) {
                            // IS THE PRESSED CONTROL STILL THERE?
                            //
                            // THAT is the whole feedback signal, and the
                            // screen's own change rate cannot be part of it.
                            // MEASURED 2026-10-30 (q27): the main menu
                            // changes 268510 pixels -- 37 % of the screen --
                            // between two readbacks, because the banner is an
                            // animation, so "the screen changed" is ALWAYS
                            // true there, and the port pressed the same
                            // decoration 45 times in a row.
                            //
                            // A press that worked takes its control AWAY: the
                            // button is gone, or the guest's own hint hand
                            // has moved somewhere else.  A press that did
                            // nothing leaves the control exactly where it
                            // was.  Twelve pixels of slack, because a
                            // control can move a little when it is pressed.
                            for (int i = 0; i < targets.count; ++i) {
                                const rr3::ui::Target& c = targets.items[i];
                                if (c.kind != s_pressed.kind) {
                                    continue;
                                }
                                const int dx = c.x - s_pressed.x;
                                const int dy = c.y - s_pressed.y;
                                if (dx > -12 && dx < 12 && dy > -12 && dy < 12) {
                                    pressedStillThere = true;
                                    break;
                                }
                            }
                            if (changed > s_maxChanged) {
                                s_maxChanged = changed;
                            }
                            if (!pressedStillThere) {
                                // The press moved the guest on: everything is
                                // a candidate again.
                                s_triedCount = 0;
                                s_waitingFeedback = false;
                            } else if (frames - s_pressFrame > 100u) {
                                // The press did nothing: leave this candidate
                                // and try the next one.
                                s_waitingFeedback = false;
                            }
                        }

                        // THE GUARD IS NARROWED, NOT LIFTED.
                        //
                        // In a race a click IS a steer, and the guest's
                        // cars are red, so the GLOVE detector
                        // false-positives on them.  That part of the
                        // old guard stands.
                        //
                        // What stood in the way of the one press that
                        // mattered is the OTHER part: the port found
                        // the guest's OWN in-race tutorial dialog's
                        // orange "continue" button and refused to
                        // touch it, so the guest sat on that dialog for
                        // a whole round (MEASURED 2026-11-02, archive
                        // 20261102-010143-eden-rr3-q98-dual-cadence: the
                        // last frame, 3000, still shows the dialog with
                        // the glove on the button).
                        //
                        // So the press is allowed when BOTH hold:
                        //
                        //   * the screen is QUIET.  A live race changes
                        //     57..100 % of its pixels between two
                        //     readbacks (measured 2026-10-30), so a
                        //     quiet screen during a race is a MODAL
                        //     DIALOGUE covering the scene.
                        //   * the target is an ACCENT-COLOURED control.
                        //     Orange and yellow are the guest's own
                        //     convention for a PRIMARY ACTION, and a red
                        //     car cannot be in either band.  The glove
                        //     stays forbidden in a race.
                        //
                        // A live race satisfies neither, so the car
                        // cannot be thrown off the track by this.
                        const bool raceClickAllowed =
                            !guestRacing || (screenQuiet && screenAccent);
                        if (!s_waitingFeedback && raceClickAllowed &&
                            !tapper.pending()) {
                            // THE SEMANTIC REQUEST.
                            //
                            // The card can NAME a control ("BTN_RACE_NOW"),
                            // and the port presses exactly that one, at the
                            // rectangle the guest's OWN screen tree gives.
                            // Nothing here is inferred: the NAME comes from
                            // the card, the RECTANGLE comes from the guest.
                            //
                            // The colour driver decides on its own what to
                            // press, which is why it pressed the same
                            // decoration 45 times in a row (measured in q27).
                            // A semantic driver that also decided on its own
                            // would make the same class of mistake with
                            // better eyesight, so it does not: it only ever
                            // presses what a human wrote down.
                            rr3::UiControl request{};
                            // A NAMED control is the front end's job.  In
                            // a race it is a steer, exactly like a
                            // glove press, so it stays blocked there.
                            if (!guestRacing &&
                                rr3::uiControlNextRequest(&request)) {
                                const int cx = request.x + request.w / 2;
                                const int cy = request.y + request.h / 2;
                                const bool inside =
                                    request.w > 0 && request.h > 0 && cx >= 0 &&
                                    cy >= 0 && cx < viewW && cy < viewH;
                                if (!inside) {
                                    // The rectangle is not somewhere a touch
                                    // can go.  Report it ONCE per request (a
                                    // per-frame report would drown the log)
                                    // and leave the request pending.
                                    static char reported[64] = {0};
                                    if (std::strcmp(reported, request.name) != 0) {
                                        std::memcpy(reported, request.name,
                                                    sizeof(reported));
                                        char diag[256];
                                        std::snprintf(
                                            diag, sizeof(diag),
                                            "frame=%llu id=%s x=%d y=%d w=%d h=%d "
                                            "view=%dx%d why=out-of-view",
                                            static_cast<unsigned long long>(frames),
                                            request.name, request.x, request.y,
                                            request.w, request.h, viewW, viewH);
                                        appendGuestBootLine(
                                            "sdmc:/switch/rr3-native-rehost.guest-view.log",
                                            "ui-ctl", 131, 0, diag);
                                    }
                                } else if (tapper.press(jniEnvironment,
                                                         activityObject, frames,
                                                         cx, cy,
                                                         "ui-press-semantic")) {
                                    rr3::uiControlServeRequest(request.name);
                                    s_waitingFeedback = true;
                                    s_pressFrame = frames;
                                    s_maxChanged = 0;
                                    char diag[256];
                                    std::snprintf(
                                        diag, sizeof(diag),
                                        "frame=%llu kind=semantic id=%s x=%d y=%d "
                                        "w=%d h=%d cx=%d cy=%d screen=%s "
                                        "controls=%d",
                                        static_cast<unsigned long long>(frames),
                                        request.name, request.x, request.y,
                                        request.w, request.h, cx, cy,
                                        rr3::uiControlSample().screen,
                                        rr3::uiControlSample().count);
                                    appendGuestBootLine(
                                        "sdmc:/switch/rr3-native-rehost.guest-view.log",
                                        "ui-press", 251, 0, diag);
                                }
                            }
                            for (int i = 0; autoPress && i < targets.count; ++i) {
                                const rr3::ui::Target& t = targets.items[i];
                                // IN A RACE, ONLY THE ACCENT COLOURS.
                                //
                                // The glove is the guest's own red hint
                                // hand, and in a race the guest's red
                                // CARS look exactly like it -- that is
                                // what the old guard was for, and it
                                // stays.  Orange and yellow are a
                                // different matter: they are the
                                // guest's own primary-action convention,
                                // and no car is painted in them.
                                if (guestRacing &&
                                    t.kind != rr3::ui::TargetKind::OrangeButton &&
                                    t.kind != rr3::ui::TargetKind::YellowButton) {
                                    continue;
                                }
                                int tries = 0;
                                int slot = -1;
                                for (int k = 0; k < s_triedCount; ++k) {
                                    if (s_tried[k].kind == t.kind &&
                                        s_tried[k].x == t.x &&
                                        s_tried[k].y == t.y) {
                                        tries = s_tried[k].attempts;
                                        slot = k;
                                        break;
                                    }
                                }
                                if (tries >= 2) {
                                    // Two presses on the same control and the
                                    // guest did not move: leave it alone and
                                    // try the next candidate.
                                    continue;
                                }
                                if (slot >= 0) {
                                    ++s_tried[slot].attempts;
                                } else if (s_triedCount <
                                           static_cast<int>(sizeof(s_tried) /
                                                            sizeof(s_tried[0]))) {
                                    s_tried[s_triedCount].kind = t.kind;
                                    s_tried[s_triedCount].x = t.x;
                                    s_tried[s_triedCount].y = t.y;
                                    s_tried[s_triedCount].attempts = 1;
                                    ++s_triedCount;
                                }
                                if (tapper.press(jniEnvironment, activityObject,
                                                 frames, t.x, t.y, "ui-press")) {
                                    s_waitingFeedback = true;
                                    s_pressFrame = frames;
                                    s_maxChanged = 0;
                                    s_pressed = t;
                                    char diag[256];
                                    const char* kind = "glove";
                                    if (t.kind ==
                                        rr3::ui::TargetKind::OrangeButton) {
                                        kind = "orange";
                                    } else if (t.kind ==
                                               rr3::ui::TargetKind::YellowButton) {
                                        kind = "yellow";
                                    }
                                    std::snprintf(
                                        diag, sizeof(diag),
                                        "frame=%llu kind=%s x=%d y=%d area=%d "
                                        "w=%d h=%d screenChanged=%d moving=%d "
                                        "racing=%d quiet=%d tried=%d",
                                        static_cast<unsigned long long>(frames),
                                        kind, t.x, t.y, t.area, t.width, t.height,
                                        changed, screenMoving ? 1 : 0,
                                        guestRacing ? 1 : 0,
                                        screenQuiet ? 1 : 0, s_triedCount);
                                    appendGuestBootLine(
                                        "sdmc:/switch/rr3-native-rehost.guest-view.log",
                                        "ui-press", 250, 0, diag);
                                }
                                break;
                            }
                        }
                    }
                }
            }

            // THE EVENT MAP LIVES IN THE GAP BETWEEN 120 AND 300.
            //
            // The guest's own screen tree says the front end goes
            // EventMapScreen at frame 180 and EventsScreen at frame 330, so the
            // event card -- the screen the user's screenshot is of -- is on
            // screen from about frame 180 to 270 and is gone before the 300
            // capture.  The schedule had 120 and then 300, so the card was
            // never on disk: three runs in a row produced no picture of it,
            // and "the card's labels overlap" could not be checked against the
            // card itself.
            //
            // 200 and 340 are inside the two windows the front end spends its
            // first frames in, and both are measured, not guessed:
            //   q70: f=150..270 screen=EventMapScreen   (the map's 3D flythrough)
            //        f=330..360 screen=EventsScreen     (the card list)
            // The schedule had 120 and then 300, so the card list was never
            // on disk: three runs in a row produced no picture of it, and
            // "the card's two labels overlap" could not be checked against the
            // card itself.
            //
            // One more capture costs about eight seconds of PNG encoding under
            // a software renderer, once.
            static const unsigned kScheduleHead[] = { 30u,  120u, 200u, 300u,
                                                      340u, 600u, 1000u };
            constexpr unsigned kScheduleFrom = 1200u;
            constexpr unsigned kScheduleStep = 200u;
            constexpr unsigned kScheduleLast = 12000u;
            static unsigned s_index = 0;
            unsigned wanted = 0u;
            if (s_index < (sizeof(kScheduleHead) / sizeof(kScheduleHead[0]))) {
                wanted = kScheduleHead[s_index];
            } else {
                wanted = kScheduleFrom +
                         (s_index - (sizeof(kScheduleHead) / sizeof(kScheduleHead[0]))) *
                             kScheduleStep;
            }
            {
                // Run the multi-pass 3D post-process pipeline (FXAA + Depth SSAO +
                // SSR + HDR Bloom + CAS + ACES + Dynamic Weather) STRICTLY during
                // live 3D race scenes (CGlobal sceneState == 1).
                //
                // Skipping this entire 10-pass + glCopyTexSubImage2D readback path
                // on Main Menu / Career / Garage / Settings eliminates menu stutter
                // completely AND prevents weather rain visuals/audio from ever
                // bleeding onto 2D menus or settings screens!
                static uint32_t s_prevCasDrawElements = 0;
                static uint64_t s_prevRaceCamBuilds = 0;
                static unsigned s_camStallFrames = 6u;
                const uint32_t curDrawElements = guestViewGlStats().drawElements;
                const bool drew3dThisFrame =
                    (curDrawElements != s_prevCasDrawElements);
                s_prevCasDrawElements = curDrawElements;

                const rr3::TimeTrialLiveState& ttLive = rr3::timeTrialLiveState();
                const bool inRace3d = ttLive.inRaceScene;
                const uint64_t curCamBuilds = rr3::timeTrialRaceCamBuildCount();
                if (!inRace3d) {
                    s_camStallFrames = 6u;
                    s_prevRaceCamBuilds = curCamBuilds;
                } else if (curCamBuilds != s_prevRaceCamBuilds) {
                    s_prevRaceCamBuilds = curCamBuilds;
                    s_camStallFrames = 0;
                } else if (s_camStallFrames < 60u) {
                    ++s_camStallFrames;
                }

                if (inRace3d && drew3dThisFrame && !rr3::guestMoneyPickerOpen()) {
                    const rr3::platform::SwitchSettings& ps =
                        rr3::switchPlatformSettings();
                    rr3::NextPostParams post{};
                    post.fxaaStrength = ps.fxaaEnabled ? 1.0f : 0.0f;
                    post.casStrength =
                        rr3::platform::casSharpenStrength(ps.casSharpen);
                    post.bloomIntensity =
                        rr3::platform::bloomIntensity(ps.bloomLevel);
                    post.bloomThreshold =
                        rr3::platform::bloomThreshold(ps.bloomLevel);
                    post.acesStrength =
                        rr3::platform::acesToneMapStrength(ps.acesToneMap);
                    post.lookStyle = static_cast<int>(ps.nextStyle);
                    post.ssaoStrength =
                        rr3::platform::ssaoStrength(ps.ssaoLevel);
                    post.ssrStrength =
                        rr3::platform::ssrStrengthForSettings(ps);

                    // Suppress weather rain visuals & SFX whenever an in-race
                    // Pause / Settings / Assists / Photo Mode / Replay /
                    // Pre-Race / Post-Race / L+R+- overlay is active or 3D
                    // driving camera updates have paused/switched away.
                    const int activeCam = rr3::timeTrialActiveRaceCamView();
                    const bool nonDrivingCam =
                        (curCamBuilds > 0u) && (activeCam < 0 || activeCam > 4);
                    const bool weatherBlockedByUi =
                        rr3::guestMoneyOverlayOpen() ||
                        rr3::guestDriverAssistsPopupActive() ||
                        rr3::guestTrackLoadingActive() ||
                        rr3::uiInRaceMenuActive() ||
                        nonDrivingCam ||
                        (s_camStallFrames >= 6u);
                    post.weatherMode =
                        weatherBlockedByUi ? 0 : static_cast<int>(ps.weatherMode);
                    post.isCockpitView = (activeCam == 1);
                    post.speedNorm = ttLive.speedKph / 240.0f;
                    post.steerNorm = rr3::timeTrialLiveSteerAxis();
                    {
                        const float rawSlip =
                            (ttLive.slipAngleDeg < 0.0f ? -ttLive.slipAngleDeg
                                                        : ttLive.slipAngleDeg) / 28.0f;
                        post.slipNorm = rawSlip > 1.0f ? 1.0f : rawSlip;
                    }
                    post.surfaceType = rr3::timeTrialLiveSurfaceType();
                    post.wiperMode = static_cast<int>(ps.wiperMode);
                    if (post.weatherMode == 0) {
                        rr3::clearWeatherRuntime();
                    } else if (post.weatherMode == 4 || post.weatherMode == 5 ||
                               rr3::weatherEffectiveMode() >= 4) {
                        if (post.ssrStrength < 0.85f) post.ssrStrength = 0.85f;
                    }
                    // Configure depth & cockpit mask capture BEFORE
                    // applyCasSharpenPass: only arm the expensive 2-stage
                    // hardware cockpit alpha mask when Weather >= 2 or SSR is
                    // active (clear dry daylight uses 1-tap uDepthTex with zero
                    // mid-frame FBO resolves!).
                    const bool needCockpitMask =
                        post.isCockpitView &&
                        (static_cast<int>(ps.weatherMode) >= 2 ||
                         post.ssrStrength > 0.001f);
                    const bool needSceneDepth =
                        (ps.ssaoLevel != platform::SsaoLevel::Off) ||
                        (post.ssrStrength > 0.001f) ||
                        (static_cast<int>(ps.weatherMode) >= 2);
                    rr3::guestViewConfigureSceneDepthCapture(
                        needSceneDepth, needCockpitMask);

                    const uint32_t liveDepthTex = rr3::guestViewLiveSceneDepthTex();
                    const int surfW = gfxRealSurfaceWidth();
                    const int surfH = gfxRealSurfaceHeight();
                    if (liveDepthTex != 0u &&
                        rr3::guestViewLiveSceneDepthWidth() == surfW &&
                        rr3::guestViewLiveSceneDepthHeight() == surfH) {
                        post.depthTex = liveDepthTex;
                        post.depthW = surfW;
                        post.depthH = surfH;
                    } else {
                        // NEVER fall back to RR3's auxiliary depthTex=4 (fbo=1/2): RR3 draws a
                        // 1/4-res (W/4 x H/4) pass into its bottom-left corner, which caused a
                        // translucent grey rectangle artifact in the bottom-left of 720p/1080p!
                        post.depthTex = 0u;
                        post.depthW = 0;
                        post.depthH = 0;
                    }
                    post.depthReversed = rr3::gfxPrimarySceneDepthReversed();
                    post.cockpitDepthTex =
                        (needCockpitMask && rr3::guestViewCockpitDepthValid())
                            ? rr3::guestViewCockpitDepthTex()
                            : 0u;
                    if (post.isActive()) {
                        rr3::applyCasSharpenPass(surfW, surfH, post);
                    }
                    rr3::guestViewResetFrameDepthState();
                } else {
                    rr3::clearWeatherRuntime();
                    rr3::guestViewConfigureSceneDepthCapture(false, false);
                }
            }
            rr3::renderTimeTrialHud(gfxRealSurfaceWidth(),
                                    gfxRealSurfaceHeight());
            rr3::renderGuestMoneyOverlay(gfxRealSurfaceWidth(),
                                         gfxRealSurfaceHeight());

            if (gfxFrameCaptureEnabled() && wanted <= kScheduleLast && frames >= wanted) {
                const unsigned at = wanted;
                ++s_index;
                // The frame-3000 capture keeps the old "LATE" label so that
                // archives before and after this change can be compared on
                // the same label; frame 30 keeps "EARLY" for the same reason.
                readbackAndLog(at == 3000 ? "LATE" : (at == 30 ? "EARLY" : "CAP"),
                               frames);
            }
        }

        // Dual-control benchmark positive-control spin (tlou-nx EXTRA_WORK):
        // default 0 us (single predicted-not-taken branch). When configured via
        // sdmc:/switch/rr3-bench.conf or rr3-gfx.conf, injects exact busy-wait
        // ticks inside the post_ms window so the harness proves sensitivity.
        static const uint32_t kBenchExtraWorkUs = rr3::gfxBenchExtraWorkUs();
        static bool s_loggedBenchControl = false;
        if (__builtin_expect(!s_loggedBenchControl, 0)) {
            s_loggedBenchControl = true;
            if (kBenchExtraWorkUs > 0u || rr3::gfxBenchControlConfigured()) {
                char bdet[128]{};
                std::snprintf(bdet, sizeof(bdet),
                              "mode=%s extra_work_us=%u tick_hz=19200000",
                              kBenchExtraWorkUs > 0u ? "extra_work" : "nothing",
                              kBenchExtraWorkUs);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "bench-control", kBenchExtraWorkUs, 0, bdet);
            }
        }
        if (__builtin_expect(kBenchExtraWorkUs > 0u, 0)) {
            const uint64_t spinTicks = (static_cast<uint64_t>(kBenchExtraWorkUs) * 192ULL) / 10ULL;
            const uint64_t spinStart = armGetSystemTick();
            while (armGetSystemTick() - spinStart < spinTicks) {
                asm volatile("" ::: "memory");
            }
        }

        const uint64_t tickSwapStart = armGetSystemTick();
        if (guestViewGlStats().drawElements == 0 &&
            guestViewGlStats().drawArrays == 0) {
            // Guest has not issued any draw calls yet: keep showing the bundled
            // ArakiW tribute splash (falling back to the host test quad only if
            // the splash PNG was unavailable).
            if (!rr3::drawBootSplashQuad(gfxRealSurfaceWidth(),
                                         gfxRealSurfaceHeight())) {
                hostDrawMagentaQuad();
            }
        }
        if (eglSwapBuffers(display, surface) != EGL_TRUE) {
            recordEglFailure(probe);
            g_frameLoopExitReason = "swap-failed";
            logFrameLoopExit(g_frameLoopExitReason, "primary-swap", frames,
                             probe, renderTarget);
            break;
        }
        // THE PRESENT, TIMED, AND THE ITERATION CLOSED.
        //
        // eglSwapBuffers is the host's display path: on Eden it is the
        // emulator's present, on a console it is NVN's.  It is the third
        // thing a frame can wait on, and the only one the port does not
        // control.
        const uint64_t tickSwap = armGetSystemTick();
        if (frames == 0) {
            noteBootTiming("first-loop-swap", frames + 1);
        }
        // Auto-clear the boot recovery marker once the guest has presented 15
        // healthy frames: normal Switch HOME -> X exits terminate the process
        // directly without returning to the dashboard, so keeping the marker
        // armed after boot used to trigger false-positive Recovery prompts on
        // the next launch. Genuine boot crashes (< 15 frames) still retain it.
        if (frames == 15) {
            (void)completeGuardedAction(
                "sdmc:/switch/rr3-native-rehost.guarded-action.pending");
            if (!gfxPerCallLog() && progressPath != nullptr) {
                (void)std::remove(progressPath);
            }
        }
        if (!notedLiveMenu && uiControlSample().screensLive > 0) {
            notedLiveMenu = true;
            noteBootTiming("first-live-menu-sample", frames + 1);
            retireGuestTeardownRepairAfterBoot();
            appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
            flushGuestProgramBinaryCache();
        }
        {
            // Track loading lifecycle: flush the persistent shader binary cache
            // once a race opens without ever calling ApmCpuBoostMode_FastLoad
            // (which throttles GPU to 76.8 MHz and forces extreme CPU/EMC OC).
            static bool s_trackLoadPending = false;
            static unsigned long long s_raceOpensAtLoad = 0;
            static unsigned long long s_loadStartFrame = 0;
            const unsigned long long curRaceOpens = guestRaceScreenOpens();
            if (!s_trackLoadPending && guestTrackLoadingActive()) {
                s_trackLoadPending = true;
                s_raceOpensAtLoad = curRaceOpens;
                s_loadStartFrame = frames;
                noteBootTiming("track-load-enter", frames + 1);
            } else if (s_trackLoadPending) {
                const bool raceReady =
                    curRaceOpens > s_raceOpensAtLoad ||
                    raceStateSample().metricsFound ||
                    (frames >= s_loadStartFrame + 1800ULL);
                if (raceReady) {
                    s_trackLoadPending = false;
                    clearGuestTrackLoading();
                    flushGuestProgramBinaryCache();
                    noteBootTiming("track-load-exit", frames + 1);
                }
            }
        }
        if (!notedRaceUi && guestRaceScreenOpens() != 0) {
            notedRaceUi = true;
            retireGuestTeardownRepairAfterBoot();
            flushGuestProgramBinaryCache();
            noteBootTiming("first-race-ui-sample", frames + 1);
        }
        prevTopTick = tickTop;
        prevRenderStartTick = tickRenderStart;
        prevRenderTick = tickRender;
        prevSwapStartTick = tickSwapStart;
        prevSwapTick = tickSwap;
        prevInputTicks = inputTicks;
        prevJniTick = jniGetFrameTicks();
        prevJniTexTick = jniGetFrameTexTicks();
        prevJniStrTick = jniGetFrameStrTicks();
        prevJniFileTick = jniGetFrameFileTicks();
        prevJniOtherTick = jniGetFrameOtherTicks();
        prevFsTick = fsGetFrameTicks();
        prevFsResolveTick = fsGetFrameResolveTicks();
        prevFsHit = fsGetFrameHits();
        prevFsMiss = fsGetFrameMisses();
        havePrevTiming = true;
        ++frames;
        // Normal exit uses the Switch HOME menu (handled via appletMainLoop()).
        // Single-pressing '+' (HidNpadButton_Plus) now pauses the game instead
        // of quitting; require a deliberate 6-button emergency chord to break
        // out of the frame loop directly.
        {
            constexpr u64 kEmergencyExitChord =
                HidNpadButton_L | HidNpadButton_R | HidNpadButton_ZL |
                HidNpadButton_ZR | HidNpadButton_Plus | HidNpadButton_Minus;
            if ((padGetButtons(&framePad) & kEmergencyExitChord) == kEmergencyExitChord &&
                (padGetButtonsDown(&framePad) &
                 (HidNpadButton_Plus | HidNpadButton_Minus)) != 0) {
                probe.frameLoopActive = false;
                g_frameLoopExitReason = "emergency-exit-chord";
            }
        }
        // THE PACE: 60 Hz, AND THE SLEEP IS THE REMAINDER OF THE BUDGET,
        // NOT THE WHOLE PERIOD.
        //
        // MEASURED 2026-11-10 (round chunk3, the race phase, 2,841 census
        // samples): the iteration's work is tt = 43.6 ms -- the guest's render
        // call 39.3 ms, the present 3.9 ms, the port's own work 0.4 ms -- and
        // the loop slept a FIXED 16.67 ms AFTER it.  So the frame PERIOD was
        // the work PLUS a whole frame: every millisecond of the guest's own
        // work was paid for twice, and the frame rate was 1/(43.6+16.7) =
        // 16.6 fps instead of the 22.9 fps the work alone allows.
        //
        // THE SLEEP IS NOW THE REMAINDER.  The period becomes
        // max(work, 16.67 ms): the port runs at 60 Hz whenever the work fits
        // in the budget, and an idle frame still sleeps the whole budget, so
        // the front end does not spin either.
        //
        // THE BUDGET IS IN TICKS, NOT NANOSECONDS: armGetSystemTick() counts
        // at armGetSystemTickFreq() (19.2 MHz on the console), while
        // svcSleepThread() takes NANOSECONDS.  Mixing the two would make the
        // budget 19.2 times too long, so it is converted here.
        {
            constexpr uint64_t kFrameBudgetNs = 16666666ULL;  // 60 Hz
            // Guest worker threads now run in parallel on cores 1 & 2 via
            // svcSetThreadCoreMask, so we no longer pay a mandatory 2 ms sleep
            // tax on every frame. When ahead of the 60 Hz budget, sleep only
            // the remaining budget; when at or over budget, yield cooperatively
            // (0 ns) without capping frame rate below 60 FPS.
            const uint64_t tickPaced = armGetSystemTick();
            const uint64_t spent = (tickPaced > tickTop) ? (tickPaced - tickTop) : 0ULL;
            const uint64_t frequency = armGetSystemTickFreq();
            const uint64_t budgetTicks =
                (frequency != 0ULL) ? (kFrameBudgetNs * frequency) / 1000000000ULL : 0ULL;
            int64_t sleepNs = 0LL;
            if (budgetTicks != 0ULL && spent < budgetTicks) {
                const uint64_t remainingNs =
                    (budgetTicks - spent) * 1000000000ULL / frequency;
                if (remainingNs > 1000000ULL) {
                    sleepNs = static_cast<int64_t>(remainingNs - 1000000ULL);
                }
            }
            svcSleepThread(sleepNs);
        }
        if (frames >= 360000ULL) { // defensive cap ~100 minutes
            g_frameLoopExitReason = "frame-cap";
            logFrameLoopExit(g_frameLoopExitReason, "frame-cap", frames,
                             probe, renderTarget);
            break;
        }
    }
    // The two break sites above have already logged with their own site names.
    // The "loop-condition" line that closes the loop is written by the caller,
    // after it has read frames back, so there is exactly one of it either way.
    stopGuestPcSampler();
    // Host GL object teardown (splash/overlay/CAS/depth) is deferred to
    // runGuestViewProbe() where liveThreads == 0 guarantees exclusive EGL
    // ownership right before releaseEgl().
    if (context->worker && display != EGL_NO_DISPLAY) {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        guestViewSetGlContextOwner(0u);
    }
    rr3::shutdownSwitchPlatform();
    flushGuestProgramBinaryCache();
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    context->done.store(true, std::memory_order_release);
    return nullptr;
}

} // namespace

// Bring a GL context up BEFORE the guest's early initialisation gets a chance
// to ask what GL it is running on.
//
// Why this exists. The guest samples glGetString(GL_VERSION) exactly once, in
// 0x128a17c: glGetString -> strstr("OpenGL ES") -> sscanf("%d.%d") into
// this->0xc (major) and this->0x10 (minor), on an object of class
// 11ndSingletonI11mtGLWrapperE. That sample happens during the guest's early
// onCreateJNI, which runs inside initializeGuestDependencies at
// main.cpp:1110. The host did not build or make current an EGL context until
// runGuestViewProbe at main.cpp:1176 -- 66 lines later. With no current
// context Mesa returns NULL, sscanf never runs, and the major version stays 0
// for the rest of the process. Every later check of that field -- including
// the GL assert guard at 0x14851e8, whose silent-return branch is
// "major < 3" -- is therefore permanently on the wrong side.
//
// Why it is a no-op for the view probe. The context here is SURFACELESS:
// EGL_NO_SURFACE for draw and read. The guest's own EGL extension list
// includes EGL_KHR_surfaceless_context, and nothing about the frame loop needs
// a window here -- it exists only so that glGetString answers. No surface is
// taken on the NWindow, so runGuestViewProbe's own ladder is untouched and
// cannot end up with two surfaces on one window. This function unbinds and
// destroys what it made, leaving the process exactly as it found it.
bool ensureEarlyGuestGlContext() {
    if (!gfxEarlyGlContext()) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gl-ctx-early", 110, 0, "disabled by conf");
        return false;
    }
    if (eglGetCurrentContext() != EGL_NO_CONTEXT) {
        // Something already made one current. Do not stack a second context on
        // top of it; the version sample that follows will be answered anyway.
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gl-ctx-early", 110, 0, "already current, skipped");
        return true;
    }

    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gl-ctx-early", 110, 0, "failed: no display");
        return false;
    }
    EGLint major = 0;
    EGLint minor = 0;
    if (eglInitialize(display, &major, &minor) != EGL_TRUE) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gl-ctx-early", 110, 0, "failed: initialize");
        return false;
    }
    constexpr EGLint configAttributes[] = {
        EGL_RED_SIZE, 8,   EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE,
    };
    EGLConfig config{};
    EGLint configCount = 0;
    if (eglChooseConfig(display, configAttributes, &config, 1, &configCount) != EGL_TRUE ||
        configCount == 0) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gl-ctx-early", 110, 0, "failed: chooseConfig");
        eglTerminate(display);
        return false;
    }
    constexpr EGLint contextAttributes[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE,
    };
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT,
                                         contextAttributes);
    if (context == EGL_NO_CONTEXT) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gl-ctx-early", 110, 0, "failed: createContext");
        eglTerminate(display);
        return false;
    }
    // Surfaceless on purpose -- see the header comment.
    if (eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context) != EGL_TRUE) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gl-ctx-early", 110, 0, "failed: makeCurrent");
        eglDestroyContext(display, context);
        eglTerminate(display);
        return false;
    }

    // Answer the question the guest is about to ask, while a context exists,
    // so the failure is visible here rather than as a mystery 0 later.
    const char* version = reinterpret_cast<const char*>(
        glGetString(GL_VERSION));
    char diag[192];
    __builtin_snprintf(diag, sizeof(diag), "surfaceless ok, glGetString=%s",
                       version != nullptr ? version : "(null)");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "gl-ctx-early", 110, 0, diag);

    // Leave the process as we found it: the view probe builds its own
    // windowed context for the frame loop, and it must not inherit this one.
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(display, context);
    eglTerminate(display);
    return true;
}

// THE TRACER NEEDS TO KNOW WHERE THE GUEST'S "DEFAULT FRAMEBUFFER" GOES.
//
// NOT in the anonymous namespace: the tracer is a different translation
// unit and has to be able to call this.
uint32_t guestViewOffscreenTargetFbo() {
    return g_hdTarget.ready ? static_cast<uint32_t>(g_hdTarget.fbo) : 0u;
}

void guestViewOffscreenTargetSize(uint32_t* width, uint32_t* height) {
    if (width != nullptr) {
        *width = static_cast<uint32_t>(g_hdTarget.width);
    }
    if (height != nullptr) {
        *height = static_cast<uint32_t>(g_hdTarget.height);
    }
}

} // namespace rr3
