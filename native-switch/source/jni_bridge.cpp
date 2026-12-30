// jni_bridge.cpp 閳?闂冭埖顔?9閿涙碍娓剁亸?JNIEnv 閹绘劒绶甸懓?//
// RR3 is a JNI MainActivity app: the game entry points are the exported
// Java_com_firemint_realracing_MainActivity_* symbols, and they talk to the
// Android runtime through the JNIEnv function table. No Android VM is
// embedded, so this file supplies a minimal host-side JNINativeInterface:
//
//  - The six slots the onCreate constructor is confirmed to use are
//    implemented for real (verified against the decompilation):
//      0x20/8 =  4  GetVersion
//      0xa8/8 = 21  NewGlobalRef
//      0xb8/8 = 23  DeleteLocalRef
//      0xf8/8 = 31  GetObjectClass
//      0x108/8= 33  GetMethodID
//      0x6d8/8=219  GetJavaVM
//  - Byte-array slots so the guest can stage PNG payloads for
//    loadTextureFromMemory (see png_decode.hpp for the decoder):
//      171 GetArrayLength
//      176 NewByteArray
//      184 GetByteArrayElements
//      192 ReleaseByteArrayElements
//      200 GetByteArrayRegion
//      208 SetByteArrayRegion
//  - A small set of common, safely-answerable slots get trivial
//    implementations (exceptions, strings, refs, RegisterNatives).
//  - Every other slot points at a per-index stub that records the slot number
//    and returns 0, so the first unsupported call is identifiable from the
//    telemetry (jniLastSlot) instead of crashing silently.
//
// Everything here must be host-TLS-free: these functions run while the guest
// TLS scope is installed (TPIDR_EL0 points at the guest TLS block), so no
// newlib calls (printf/malloc/...) may be made. svcOutputDebugString is a raw
// svc and is safe.
//
// Diagnostic: every JNI call the guest makes is pushed into the per-thread
// census ring (see pthread_bridge.cpp) so a JNI stub that returns a dummy
// object shows up IN ORDER next to the host imports around it. Without this
// the census could only see libc/pthread imports, and the JNI surface -- the
// most likely source of a rejected Surface/Context/window handle -- was
// invisible in the frozen thread's history.

#include "rr3/jni_bridge.hpp"

#include <switch.h>
#include <GLES2/gl2.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdarg>
#include <cstdlib>

#include "rr3/elf_preflight.hpp"
#include "rr3/gfx_backend.hpp"
#include "rr3/guest_view_trace.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/switch_platform.hpp"
#include "rr3/tls_probe.hpp"
#include "rr3/png_decode.hpp"

// The one-frame-deferred answer queue the Cloudcell facades owe the engine,
// and the by-name guest-export resolver behind it. Both are shared with
// jni_compat/classes/rr3_Platform.cpp, which answers Platform.showMessage
// through the in-process class table; the guest reaches the same dialog
// through the JNIEnv vtable implemented here, so both paths have to enqueue
// into the same queue.
#include "eap_port/trace_adapter.h"
#include "jni_compat/classes/cc_http_headers.h"
#include "jni_compat/classes/cloudcell_defer.h"
#include "jni_compat/classes/cloudcell_natives.h"
#include "jni_compat/classes/glyph_vector.h"

// The Java side of the one class the guest binds natives for
// (csdk/glucentralservices/eventbus/ServerEventBus). The header carries the
// measurement that says why the port is that side, and the decompiled-Java
// citations for what that class's Java-visible behaviour is.
#include "jni_compat/classes/csdk_eventbus.h"

// For ClassRegistry / ManagedMethod, so the call slots can be pointed at the
// stubs in jni_compat/classes/. Nothing from that directory is currently
// reachable from here: jniGetMethodID hands back a JniMethodRecord and every
// call slot stops at "log and return", so a class the guest resolves and a
// method it then calls are both real and both completely unanswered.
//
// Added 2026-10-19, behind ccdisp. See dispatchManagedVoid below.
#include "jni_compat/jni_internals.h"

namespace rr3 {

std::atomic<uint64_t> g_frameJniTicks{0};
std::atomic<uint64_t> g_frameJniTexTicks{0};
std::atomic<uint64_t> g_frameJniStrTicks{0};
std::atomic<uint64_t> g_frameJniFileTicks{0};
std::atomic<uint64_t> g_frameJniOtherTicks{0};

static thread_local bool s_timeThreadJni = false;
static thread_local uint64_t s_slowestThreadJniTicks = 0;
static thread_local char s_slowestThreadJniSite[96]{};

void jniBeginThreadCallTiming() {
    s_slowestThreadJniTicks = 0;
    s_slowestThreadJniSite[0] = '\0';
    s_timeThreadJni = true;
}

const char* jniEndThreadCallTiming(uint64_t* outTicks) {
    s_timeThreadJni = false;
    *outTicks = s_slowestThreadJniTicks;
    return s_slowestThreadJniSite[0] ? s_slowestThreadJniSite : "none";
}

// Tracking dominant call site across frames
struct JniCallSiteRecord {
    const char* name;
    std::atomic<uint64_t> ticks;
    std::atomic<uint32_t> count;
};

constexpr size_t kMaxTrackedSites = 32;
static JniCallSiteRecord s_trackedSites[kMaxTrackedSites]{};
static std::atomic<size_t> s_trackedSiteCount{0};

static bool rawEqualsEarly(const char* left, const char* right) {
    if (left == nullptr || right == nullptr) {
        return left == right;
    }
    size_t index = 0;
    while (index < 192 && left[index] == right[index]) {
        if (left[index] == '\0') {
            return true;
        }
        ++index;
    }
    return false;
}

static void recordJniCallSiteTicks(const char* name, uint64_t ticks) {
    if (name == nullptr || ticks == 0) return;
    const size_t count = s_trackedSiteCount.load(std::memory_order_relaxed);
    for (size_t i = 0; i < count && i < kMaxTrackedSites; ++i) {
        if (s_trackedSites[i].name != nullptr && rawEqualsEarly(s_trackedSites[i].name, name)) {
            s_trackedSites[i].ticks.fetch_add(ticks, std::memory_order_relaxed);
            s_trackedSites[i].count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    if (count < kMaxTrackedSites) {
        const size_t idx = s_trackedSiteCount.fetch_add(1, std::memory_order_relaxed);
        if (idx < kMaxTrackedSites) {
            s_trackedSites[idx].name = name;
            s_trackedSites[idx].ticks.store(ticks, std::memory_order_relaxed);
            s_trackedSites[idx].count.store(1, std::memory_order_relaxed);
        }
    }
}

void jniResetFrameTicks() {
    g_frameJniTicks.store(0, std::memory_order_relaxed);
    g_frameJniTexTicks.store(0, std::memory_order_relaxed);
    g_frameJniStrTicks.store(0, std::memory_order_relaxed);
    g_frameJniFileTicks.store(0, std::memory_order_relaxed);
    g_frameJniOtherTicks.store(0, std::memory_order_relaxed);
}

uint64_t jniGetFrameTicks() {
    return g_frameJniTicks.load(std::memory_order_relaxed);
}

uint64_t jniGetFrameTexTicks() {
    return g_frameJniTexTicks.load(std::memory_order_relaxed);
}

uint64_t jniGetFrameStrTicks() {
    return g_frameJniStrTicks.load(std::memory_order_relaxed);
}

uint64_t jniGetFrameFileTicks() {
    return g_frameJniFileTicks.load(std::memory_order_relaxed);
}

uint64_t jniGetFrameOtherTicks() {
    return g_frameJniOtherTicks.load(std::memory_order_relaxed);
}

const char* jniGetDominantSite(uint64_t* outTicks) {
    size_t count = s_trackedSiteCount.load(std::memory_order_relaxed);
    if (count > kMaxTrackedSites) count = kMaxTrackedSites;
    const char* bestName = "none";
    uint64_t bestTicks = 0;
    for (size_t i = 0; i < count; ++i) {
        uint64_t t = s_trackedSites[i].ticks.load(std::memory_order_relaxed);
        if (t > bestTicks) {
            bestTicks = t;
            bestName = s_trackedSites[i].name != nullptr ? s_trackedSites[i].name : "unknown";
        }
    }
    if (outTicks != nullptr) *outTicks = bestTicks;
    return bestName;
}

// Defined in pthread_bridge.cpp. Declared here so the JNI call paths below can
// push themselves into the per-thread census ring.
void censusNoteImportFrom(const void* returnAddress, const char* symbol);

namespace {

constexpr size_t kJniSlotCount = rr3::kJniSlotCount;

// Telemetry for unimplemented slots: the same stubs serve every JNI phase, so
// these are total counters snapped into a JniSlotHistogram at phase boundaries.
// Diffing two snapshots attributes each phase exactly.
uint32_t g_jniUnhandledCalls = 0;
uint32_t g_jniLastSlot = 0xffffffffu;
uint32_t g_jniMethodBindings = 0;
uint32_t g_jniSlotHits[kJniSlotCount]{};

JniSlotHistogram snapshotJniHistogram() {
    JniSlotHistogram histogram{};
    for (size_t slot = 0; slot < kJniSlotCount; ++slot) {
        histogram.slotHits[slot] = g_jniSlotHits[slot];
    }
    histogram.unhandledCalls = g_jniUnhandledCalls;
    histogram.lastSlot = g_jniLastSlot;
    histogram.methodBindings = g_jniMethodBindings;
    return histogram;
}

// Returns the per-phase histogram: caller-provided phase slice minus the
// before-phase baseline (which is the last phase's snapshot).
JniSlotHistogram diffJniHistogram(const JniSlotHistogram& after,
                                  const JniSlotHistogram& before) {
    JniSlotHistogram delta{};
    for (size_t slot = 0; slot < kJniSlotCount; ++slot) {
        delta.slotHits[slot] = after.slotHits[slot] - before.slotHits[slot];
    }
    delta.unhandledCalls = after.unhandledCalls - before.unhandledCalls;
    delta.lastSlot = after.unhandledCalls > before.unhandledCalls
        ? after.lastSlot : 0xffffffffu;
    delta.methodBindings = after.methodBindings - before.methodBindings;
    return delta;
}

// Opaque sentinel objects. JNI handles are opaque to the guest: it only
// stores them and hands them back, so the address of any stable storage is a
// valid fake handle. The activity object must be non-null 閳?the guest
// JNIObject ctor error-paths on a null jobject.
char g_fakeActivityObject{};
char g_fakeClassObject{};
char g_fakeMethodId{};
char g_fakeFieldId{};
char g_fakeObjectObject{};

// --- per-object handles, enabled by "objid=1" -------------------------------
//
// The header sits immediately BEFORE the instance storage the guest sees. That
// placement is what keeps both halves working at once: the ManagedMethods do
// `(CCAccountManager *)self` and write at +0 and +8, so `self` has to BE the
// instance base; and the class has to be reachable from `self`, so it lives
// just behind it.
//
// Sized against Class::instance_size with headroom -- the largest registered
// facade is CCHttpRequest (jni_compat/classes/cc_http_request.cpp), which
// holds a 4 KB request body inline: 8 (vptr) + 8 (callback) + 4 + 4 (flags)
// + 4096 (body) + 8 (bodyLen) = 4128 bytes.
//
// RAISED 512 -> 4608 on 2026-10-21. The old 512 B could not hold that
// facade, and the slot is NOT sized from Class::instance_size: newFakeObject
// hands out a fixed stride. A facade that does not fit writes over the
// neighbouring pool slots and over their headers, which is a silent
// corruption of every other live object. The HttpRequest facade is the first
// one that needs more than the old figure.
//
// The pool is static, so the cost is BSS only: 512 slots x 4624 B = 2.26 MB,
// next to the 4 MB byte-array pool this file already carries.
struct FakeObjectHeader {
    uint32_t magic;      // 'FOBJ' (0 when released to the free queue)
    uint16_t localRefs;  // local reference count (0xFFFF = pinned immortal)
    uint16_t globalRefs; // global reference count (0xFFFF = pinned immortal)
    uintptr_t clazz;
};
constexpr uint32_t kFakeObjectMagic = 0x4A424F46;  // FOBJ
constexpr size_t kFakeObjectSlots = 8192;
constexpr size_t kFakeObjectInstance = kFakeObjectInstanceBytes;
constexpr size_t kFakeObjectStride = sizeof(FakeObjectHeader) + kFakeObjectInstance;
static_assert(sizeof(FakeObjectHeader) == 16, "header must stay 16 bytes");
static_assert(kFakeObjectStride % 8 == 0, "instances must stay 8-aligned");

alignas(8) unsigned char g_fakeObjectPool[kFakeObjectSlots * kFakeObjectStride];
Mutex g_fakeObjectMutex{};
size_t g_fakeObjectFreeQueue[kFakeObjectSlots]{};
size_t g_fakeObjectFreeHead = 0;
size_t g_fakeObjectFreeTail = 0;
size_t g_fakeObjectFreeCount = 0;
size_t g_fakeObjectHighWater = 0;
size_t g_fakeObjectWrapCursor = 0;
std::atomic<size_t> g_fakeObjectUsed{0};
std::atomic<size_t> g_fakeObjectLive{0};
std::atomic<size_t> g_fakeObjectOverflow{0};
std::atomic<size_t> g_fakeObjectReused{0};
std::atomic<size_t> g_fakeObjectRecycled{0};

// --- handle registry --------------------------------------------------------
//
// REPLACES the hand-written range table this file used to answer "who handed
// the guest this pointer". That table listed nine arrays and reported "host
// range, unknown table" for an address that was in fact a static global nobody
// had listed -- and a list that can silently miss is the same defect as a
// capacity that silently aliases. Producers register instead; the question
// "who gave out this handle" then has one answer that cannot drift.
//
// Sized well past what a run produces; a duplicate registration is cheap and
// harmless, so several producers register the same shared sentinel.
struct HostHandle {
    uintptr_t address;
    const char* producer;
};
constexpr size_t kHostHandleSlots = 8192;
Mutex g_hostHandleMutex{};
HostHandle g_hostHandles[kHostHandleSlots]{};
std::atomic<size_t> g_hostHandleCount{0};
std::atomic<size_t> g_hostHandleOverflow{0};

const char* hostHandleProducer(uintptr_t address);

void registerHostHandle(uintptr_t address, const char* producer) {
    if (address == 0 || producer == nullptr) {
        return;
    }
    size_t overflowNum = 0;
    mutexLock(&g_hostHandleMutex);
    const size_t count = g_hostHandleCount.load(std::memory_order_relaxed);
    const size_t limit = count < kHostHandleSlots ? count : kHostHandleSlots;
    for (size_t i = limit; i-- > 0;) {
        if (g_hostHandles[i].address == address) {
            g_hostHandles[i].producer = producer;
            mutexUnlock(&g_hostHandleMutex);
            return;
        }
    }
    if (count >= kHostHandleSlots) {
        overflowNum = g_hostHandleOverflow.fetch_add(1, std::memory_order_relaxed) + 1;
        mutexUnlock(&g_hostHandleMutex);
        if (overflowNum <= 4) {
            char details[160];
            __builtin_snprintf(details, sizeof(details),
                               "handle registry full at %u entries; %p from %s "
                               "unattributed (overflow #%u)",
                               (unsigned)kHostHandleSlots, (void *)address, producer,
                               (unsigned)overflowNum);
            guestViewWideLog("jni-handle-registry", (unsigned long long)overflowNum,
                             (unsigned long long)address, details);
        }
        return;
    }
    g_hostHandles[count].address = address;
    g_hostHandles[count].producer = producer;
    g_hostHandleCount.store(count + 1, std::memory_order_release);
    mutexUnlock(&g_hostHandleMutex);
}

// Last registration wins, which is right: a shared sentinel produced by a
// later path should report that later path.
bool isJniStringTableAddress(uintptr_t address);
bool isFakeClassTableAddress(uintptr_t address);

const char* hostHandleProducer(uintptr_t address) {
    if (address == 0) {
        return nullptr;
    }
    const uintptr_t poolStart = reinterpret_cast<uintptr_t>(g_fakeObjectPool);
    const uintptr_t poolEnd = poolStart + sizeof(g_fakeObjectPool);
    if (address >= poolStart && address < poolEnd) {
        return "jniNewObjectV/pool";
    }
    if (isJniStringTableAddress(address)) {
        return "makeJniString/table";
    }
    if (isFakeClassTableAddress(address)) {
        return "classHandleFor/new";
    }
    mutexLock(&g_hostHandleMutex);
    const size_t count = g_hostHandleCount.load(std::memory_order_acquire);
    const size_t limit = count < kHostHandleSlots ? count : kHostHandleSlots;
    const char* found = nullptr;
    for (size_t i = limit; i-- > 0;) {
        if (g_hostHandles[i].address == address) {
            found = g_hostHandles[i].producer;
            break;
        }
    }
    mutexUnlock(&g_hostHandleMutex);
    return found;
}

// Accepts a jobject only if it is exactly an instance base in this pool AND
// the header behind it carries our magic. Anything else -- the Font, the
// sentinels, a real guest pointer -- returns null and keeps the old path.
FakeObjectHeader* fakeObjectHeaderFor(uintptr_t object) {
    if (object == 0) {
        return nullptr;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(g_fakeObjectPool);
    if (object < start + sizeof(FakeObjectHeader)) {
        return nullptr;
    }
    const uintptr_t rel = object - start - sizeof(FakeObjectHeader);
    if (rel % kFakeObjectStride != 0 || rel / kFakeObjectStride >= kFakeObjectSlots) {
        return nullptr;
    }
    FakeObjectHeader* header =
        reinterpret_cast<FakeObjectHeader*>(object - sizeof(FakeObjectHeader));
    return header->magic == kFakeObjectMagic ? header : nullptr;
}

uintptr_t newFakeObject(uintptr_t clazz) {
    mutexLock(&g_fakeObjectMutex);
    size_t index = 0;
    bool emergencyEvict = false;
    uintptr_t evictedInstance = 0;
    if (g_fakeObjectFreeCount > 0) {
        index = g_fakeObjectFreeQueue[g_fakeObjectFreeHead];
        g_fakeObjectFreeHead = (g_fakeObjectFreeHead + 1) % kFakeObjectSlots;
        --g_fakeObjectFreeCount;
        g_fakeObjectRecycled.fetch_add(1, std::memory_order_relaxed);
    } else if (g_fakeObjectHighWater < kFakeObjectSlots) {
        index = g_fakeObjectHighWater++;
    } else {
        // Emergency fallback only if all kFakeObjectSlots handles remain pinned
        // simultaneously. Prefer unpinned local-only slots over global-referenced
        // cached handles (e.g., Font/GlyphVector globals) before wrapping.
        size_t candidate = g_fakeObjectWrapCursor;
        bool foundUnpinned = false;
        for (size_t probe = 0; probe < kFakeObjectSlots; ++probe) {
            const size_t tryIdx = (g_fakeObjectWrapCursor + probe) % kFakeObjectSlots;
            const FakeObjectHeader* tryHdr = reinterpret_cast<const FakeObjectHeader*>(
                g_fakeObjectPool + tryIdx * kFakeObjectStride);
            if (tryHdr->magic != kFakeObjectMagic ||
                (tryHdr->globalRefs == 0 && tryHdr->localRefs != 0xFFFFu)) {
                candidate = tryIdx;
                foundUnpinned = true;
                break;
            }
        }
        if (!foundUnpinned) {
            for (size_t probe = 0; probe < kFakeObjectSlots; ++probe) {
                const size_t tryIdx = (g_fakeObjectWrapCursor + probe) % kFakeObjectSlots;
                const FakeObjectHeader* tryHdr = reinterpret_cast<const FakeObjectHeader*>(
                    g_fakeObjectPool + tryIdx * kFakeObjectStride);
                if (tryHdr->globalRefs != 0xFFFFu) {
                    candidate = tryIdx;
                    break;
                }
            }
        }
        index = candidate;
        g_fakeObjectWrapCursor = (index + 1) % kFakeObjectSlots;
        emergencyEvict = true;
        evictedInstance = reinterpret_cast<uintptr_t>(
            g_fakeObjectPool + index * kFakeObjectStride + sizeof(FakeObjectHeader));
        const size_t over = ++g_fakeObjectOverflow;
        if (over <= 4) {
            char details[192];
            __builtin_snprintf(details, sizeof(details),
                               "object pool exhausted at %u slots; recycling "
                               "(overflow #%u, recycled %u)",
                               (unsigned)kFakeObjectSlots, (unsigned)over,
                               (unsigned)g_fakeObjectReused.load(
                                   std::memory_order_relaxed) + 1);
            guestViewWideLog("jni-object-pool", (unsigned long long)over,
                             (unsigned long long)index, details);
        }
        g_fakeObjectReused.fetch_add(1, std::memory_order_relaxed);
    }
    g_fakeObjectUsed.fetch_add(1, std::memory_order_relaxed);
    if (!emergencyEvict) {
        g_fakeObjectLive.fetch_add(1, std::memory_order_relaxed);
    }
    FakeObjectHeader* header =
        reinterpret_cast<FakeObjectHeader*>(g_fakeObjectPool + index * kFakeObjectStride);
    __builtin_memset(g_fakeObjectPool + index * kFakeObjectStride, 0, kFakeObjectStride);
    header->magic = kFakeObjectMagic;
    header->localRefs = 1;
    header->globalRefs = 0;
    header->clazz = clazz;
    const uintptr_t instance = reinterpret_cast<uintptr_t>(header + 1);
    if (evictedInstance != 0) {
        glyphvector::onDeleteObject(evictedInstance);
    }
    mutexUnlock(&g_fakeObjectMutex);
    return instance;
}

void pinFakeObject(uintptr_t object) {
    if (object == 0) {
        return;
    }
    mutexLock(&g_fakeObjectMutex);
    FakeObjectHeader* header = fakeObjectHeaderFor(object);
    if (header != nullptr) {
        header->localRefs = 0xFFFFu;
        header->globalRefs = 0xFFFFu;
    }
    mutexUnlock(&g_fakeObjectMutex);
}

void retainFakeObject(uintptr_t object, bool global) {
    if (object == 0) {
        return;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(g_fakeObjectPool);
    const uintptr_t end = start + sizeof(g_fakeObjectPool);
    if (object < start + sizeof(FakeObjectHeader) || object >= end) {
        return;
    }
    mutexLock(&g_fakeObjectMutex);
    FakeObjectHeader* header = fakeObjectHeaderFor(object);
    if (header != nullptr) {
        if (global) {
            if (header->globalRefs < 0xFFFEu) {
                ++header->globalRefs;
            }
        } else {
            if (header->localRefs < 0xFFFEu) {
                ++header->localRefs;
            }
        }
    }
    mutexUnlock(&g_fakeObjectMutex);
}

void releaseFakeObject(uintptr_t object, bool global) {
    if (object == 0) {
        return;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(g_fakeObjectPool);
    const uintptr_t end = start + sizeof(g_fakeObjectPool);
    if (object < start + sizeof(FakeObjectHeader) || object >= end) {
        return;
    }
    mutexLock(&g_fakeObjectMutex);
    FakeObjectHeader* header = fakeObjectHeaderFor(object);
    if (header != nullptr) {
        if (global) {
            if (header->globalRefs != 0xFFFFu && header->globalRefs > 0) {
                --header->globalRefs;
            }
        } else {
            if (header->localRefs != 0xFFFFu && header->localRefs > 0) {
                --header->localRefs;
            }
        }
        if (header->localRefs == 0 && header->globalRefs == 0) {
            const size_t index =
                (object - start - sizeof(FakeObjectHeader)) / kFakeObjectStride;
            glyphvector::onDeleteObject(object);
            header->magic = 0;
            header->clazz = 0;
            if (g_fakeObjectFreeCount < kFakeObjectSlots) {
                g_fakeObjectFreeQueue[g_fakeObjectFreeTail] = index;
                g_fakeObjectFreeTail = (g_fakeObjectFreeTail + 1) % kFakeObjectSlots;
                ++g_fakeObjectFreeCount;
            }
            g_fakeObjectLive.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    mutexUnlock(&g_fakeObjectMutex);
}

// Mirrors com.firemint.realracing.TextureInfo (defined after raw* helpers).
struct FakeTextureInfo {
    uint32_t magic; // 'TEXI'
    int32_t texId;
    int32_t width;
    int32_t height;
    int32_t texWidth;
    int32_t texHeight;
};
constexpr uint32_t kTextureInfoMagic = 0x49584554; // TEXI
constexpr size_t kMaxTextureInfos = 128;
Mutex g_textureInfoMutex{};
FakeTextureInfo g_textureInfos[kMaxTextureInfos]{};
size_t g_textureInfoCount = 0;

// Defined below with the other raw helpers; declared here so the jbyteArray
// pool can log without depending on definition order.
void rawLog(const char* text);

// ---- per-call file logging: one shared budget ------------------------------
//
// Every appendGuestBootLine in this file is an fopen/fprintf/fclose. It is
// deliberately fsync-free (recovery_guard.cpp), but it is still three SD-card
// syscalls, and Eden's filesystem HLE warns on a partial stat() for OUR OWN two
// log files on the way in: 911 `GetFileTimeStampRaw ... (Partial
// Implementation) called` lines in the archived 20261003-165034 run, 565 of them
// naming rr3-native-rehost.guest-view.log. Calling that per guest object-method
// call is not a diagnostic, it is an I/O amplifier on the hot route.
//
// Bounded in the kCloudcellSlotTraceBudget shape already used by
// cloudcellTraceSlot (guest_view_probe.cpp): ONE global atomic, relaxed, no
// mutex, no per-thread dedup, unsigned wrap so a read of 0 stays 0. A
// suppressed call therefore costs two relaxed atomics and no syscall, no
// snprintf, no allocation, and nothing that could stall the emulator's
// scheduler -- the 187 s of CPU an earlier std::mutex on this path cost.
//
// The budget is shared rather than per-site on purpose: a per-site cap would
// let one noisy dispatcher spend the whole log and starve the other, and a
// single total is the number a run actually needs ("how many per-call writes
// did we drop"). Which site was suppressed is carried on the cap line.
constexpr unsigned kPerCallLogBudget = 64;
std::atomic<unsigned> g_perCallLogUsed{0};
std::atomic<unsigned long long> g_perCallLogSuppressed{0};
std::atomic<unsigned long long> g_perCallLogEmitted{0};

// Emits the running total only when it has at least doubled since the last
// report, so the line count is O(log N) whatever N is. Deliberately not a
// timer. Two callers, both already on an existing path: the gate below reports
// at every power of two from the suppressed site itself, which is why a run
// that wedges or is powered off still leaves the last few doublings in the log
// as phase=per-call-log-cap; this function adds the absolute total at the JNI
// phase boundary guest_view_probe.cpp already snapshots at. A shutdown-only
// report was rejected because the runs this instrumentation exists for are the
// ones that never reach a shutdown hook.
void perCallLogReport(const char* where) {
    const unsigned long long suppressed =
        g_perCallLogSuppressed.load(std::memory_order_relaxed);
    // Benign data race: a lost update costs one duplicated or skipped report
    // line and nothing else, which is not worth a lock on this path.
    static unsigned long long s_lastReported = 0;
    if (suppressed == 0 || suppressed < s_lastReported * 2) {
        return;
    }
    s_lastReported = suppressed;
    char details[224];
    __builtin_snprintf(
        details, sizeof(details),
        "where=%s suppressed_total=%llu emitted_total=%llu shared_budget=%u "
        "(budget exhausted: further per-call file writes dropped; the site that "
        "ran it dry is on phase=per-call-log-cap)",
        where, suppressed,
        (unsigned long long)g_perCallLogEmitted.load(std::memory_order_relaxed),
        kPerCallLogBudget);
    guestViewWideLog("per-call-log-suppressed", suppressed, kPerCallLogBudget,
                     details);
}

// True when the caller may spend a file write. False means the line was
// suppressed AND counted, which is the number a run needs to show the cap
// engaged rather than merely showing a shorter log.
bool perCallLogAllow(const char* site) {
    if (!rr3::gfxPerCallLog()) {
        return false;
    }
    if (g_perCallLogUsed.load(std::memory_order_relaxed) >= kPerCallLogBudget ||
        g_perCallLogUsed.fetch_add(1, std::memory_order_relaxed) >= kPerCallLogBudget) {
        const unsigned long long n =
            g_perCallLogSuppressed.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((n & (n - 1)) == 0) {
            // Power of two: one report per doubling, and the first one says
            // which site ran the budget dry.
            char details[192];
            __builtin_snprintf(details, sizeof(details),
                               "site=%s suppressed_total=%llu emitted_total=%llu "
                               "shared_budget=%u (budget exhausted)",
                               site, n,
                               (unsigned long long)g_perCallLogEmitted.load(
                                   std::memory_order_relaxed),
                               kPerCallLogBudget);
            guestViewWideLog("per-call-log-cap", n, kPerCallLogBudget, details);
        }
        return false;
    }
    g_perCallLogEmitted.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Split-tr frame timing instrument: time spent inside the port's JNI dispatch
// entry points. Measured in armGetSystemTick() cycles, converted to ms on the
// census line, split into TEXTURE / STRING / FILE / OTHER buckets.
enum class JniBucket : uint8_t {
    Other = 0,
    Texture = 1,
    String = 2,
    File = 3,
    Count = 4
};

static thread_local int s_jniDepth = 0;
static thread_local JniBucket s_currentJniBucket = JniBucket::Other;
static thread_local const char* s_currentJniSite = nullptr;

static bool hasSubstrEarly(const char* str, const char* sub) {
    if (str == nullptr || sub == nullptr) return false;
    for (size_t i = 0; str[i] != '\0' && i < 256; ++i) {
        size_t j = 0;
        while (sub[j] != '\0' && str[i + j] == sub[j]) {
            ++j;
        }
        if (sub[j] == '\0') return true;
    }
    return false;
}

static JniBucket classifyJniCall(const char* name, const char* cls = nullptr) {
    if (name != nullptr) {
        if (rawEqualsEarly(name, "loadTextureFromMemory") ||
            rawEqualsEarly(name, "createTexture") ||
            rawEqualsEarly(name, "renderToTexture") ||
            rawEqualsEarly(name, "loadBitmap") ||
            rawEqualsEarly(name, "loadBitmapDynamic") ||
            rawEqualsEarly(name, "loadGlyph") ||
            rawEqualsEarly(name, "texId") ||
            rawEqualsEarly(name, "texWidth") ||
            rawEqualsEarly(name, "texHeight")) {
            return JniBucket::Texture;
        }
        if (rawEqualsEarly(name, "NewString") ||
            rawEqualsEarly(name, "NewStringUTF") ||
            rawEqualsEarly(name, "GetStringUTFChars") ||
            rawEqualsEarly(name, "GetStringUTFLength") ||
            rawEqualsEarly(name, "ReleaseStringUTFChars") ||
            rawEqualsEarly(name, "GetStringChars") ||
            rawEqualsEarly(name, "ReleaseStringChars") ||
            rawEqualsEarly(name, "GetStringLength")) {
            return JniBucket::String;
        }
        if (rawEqualsEarly(name, "getAppPath") ||
            rawEqualsEarly(name, "getExternalStorageDir") ||
            rawEqualsEarly(name, "getExternalStorageState") ||
            rawEqualsEarly(name, "extractRes")) {
            return JniBucket::File;
        }
    }
    if (cls != nullptr) {
        if (hasSubstrEarly(cls, "EAIO") ||
            hasSubstrEarly(cls, "StorageDirectory") ||
            hasSubstrEarly(cls, "AppDataDirectory") ||
            hasSubstrEarly(cls, "AssetManager")) {
            return JniBucket::File;
        }
    }
    return JniBucket::Other;
}

class ScopedJniTimer {
    uint64_t m_start;
    bool m_active;
    JniBucket m_prevBucket;
    const char* m_prevSite;
public:
    explicit ScopedJniTimer(JniBucket bucket = JniBucket::Other, const char* site = nullptr)
        : m_start(0), m_active(false), m_prevBucket(s_currentJniBucket), m_prevSite(s_currentJniSite) {
        if (s_jniDepth++ == 0) {
            m_start = armGetSystemTick();
            m_active = true;
            s_currentJniBucket = bucket;
            s_currentJniSite = site;
        } else if (bucket != JniBucket::Other) {
            s_currentJniBucket = bucket;
            if (site != nullptr) {
                s_currentJniSite = site;
            }
        }
    }
    void set(JniBucket b, const char* site = nullptr) {
        s_currentJniBucket = b;
        if (site != nullptr) {
            s_currentJniSite = site;
        }
    }
    ~ScopedJniTimer() {
        if (m_active) {
            const uint64_t end = armGetSystemTick();
            if (end > m_start) {
                const uint64_t elapsed = end - m_start;
                if (s_timeThreadJni && elapsed > s_slowestThreadJniTicks) {
                    s_slowestThreadJniTicks = elapsed;
                    __builtin_snprintf(s_slowestThreadJniSite, sizeof(s_slowestThreadJniSite),
                                       "%.95s", s_currentJniSite != nullptr
                                                    ? s_currentJniSite : "unlabelled");
                }
                g_frameJniTicks.fetch_add(elapsed, std::memory_order_relaxed);
                switch (s_currentJniBucket) {
                    case JniBucket::Texture:
                        g_frameJniTexTicks.fetch_add(elapsed, std::memory_order_relaxed);
                        break;
                    case JniBucket::String:
                        g_frameJniStrTicks.fetch_add(elapsed, std::memory_order_relaxed);
                        break;
                    case JniBucket::File:
                        g_frameJniFileTicks.fetch_add(elapsed, std::memory_order_relaxed);
                        break;
                    default:
                        g_frameJniOtherTicks.fetch_add(elapsed, std::memory_order_relaxed);
                        break;
                }
                if (s_currentJniSite != nullptr) {
                    recordJniCallSiteTicks(s_currentJniSite, elapsed);
                }
            }
            s_currentJniBucket = JniBucket::Other;
            s_currentJniSite = nullptr;
        } else {
            s_currentJniBucket = m_prevBucket;
            s_currentJniSite = m_prevSite;
        }
        --s_jniDepth;
    }
};

// ---- fake jbyteArray pool --------------------------------------------------
// Guest code creates byte[] via NewByteArray, fills it, then hands the handle
// to loadTextureFromMemory. Handles are opaque FakeByteArray records whose
// data pointer lands in a static bump pool (recycled when full).

struct FakeByteArray {
    uint32_t magic;   // 'ARRB'
    int32_t length;
    int32_t capacity;
    uint8_t* data;    // heap-allocated per-array buffer, freed on release/eviction
    uint16_t localRefs;
    uint16_t globalRefs;
    uint16_t elementsPinned;
    uint8_t pinned;   // non-zero for long-lived host-owned buffers (e.g. Font::bmpData)
};

constexpr uint32_t kByteArrayMagic = 0x42525241;  // ARRB
constexpr size_t kMaxByteArrays = 512;
constexpr size_t kMaxSingleByteArrayBytes = 16u * 1024u * 1024u;
Mutex g_byteArrayMutex{};
FakeByteArray g_byteArrays[kMaxByteArrays]{};
size_t g_byteArrayCursor = 0;

FakeByteArray* asByteArrayLocked(uintptr_t handle) {
    if (handle == 0) {
        return nullptr;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_byteArrays[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_byteArrays[kMaxByteArrays]);
    if (handle < start || handle >= end ||
        (handle - start) % sizeof(FakeByteArray) != 0) {
        return nullptr;
    }
    FakeByteArray* array = reinterpret_cast<FakeByteArray*>(handle);
    if (array->magic != kByteArrayMagic) {
        return nullptr;
    }
    return array;
}

FakeByteArray* asByteArray(uintptr_t handle) {
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(handle);
    mutexUnlock(&g_byteArrayMutex);
    return array;
}

void retainByteArray(uintptr_t handle, bool global) {
    if (handle == 0) {
        return;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_byteArrays[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_byteArrays[kMaxByteArrays]);
    if (handle < start || handle >= end) {
        return;
    }
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(handle);
    if (array != nullptr) {
        if (global) {
            if (array->globalRefs < 0xFFFEu) ++array->globalRefs;
        } else {
            if (array->localRefs < 0xFFFEu) ++array->localRefs;
        }
    }
    mutexUnlock(&g_byteArrayMutex);
}

void releaseByteArray(uintptr_t handle, bool global) {
    if (handle == 0) {
        return;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_byteArrays[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_byteArrays[kMaxByteArrays]);
    if (handle < start || handle >= end) {
        return;
    }
    uint8_t* toFree = nullptr;
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(handle);
    if (array != nullptr) {
        if (global) {
            if (array->globalRefs > 0) --array->globalRefs;
        } else {
            if (array->localRefs > 0) --array->localRefs;
        }
        if (array->localRefs == 0 && array->globalRefs == 0 &&
            array->elementsPinned == 0 && array->pinned == 0) {
            toFree = array->data;
            array->magic = 0;
            array->length = 0;
            array->capacity = 0;
            array->data = nullptr;
        }
    }
    mutexUnlock(&g_byteArrayMutex);
    if (toFree != nullptr) {
        std::free(toFree);
    }
}

void pinByteArray(uintptr_t handle, bool pinned) {
    if (handle == 0) {
        return;
    }
    uint8_t* toFree = nullptr;
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(handle);
    if (array != nullptr) {
        array->pinned = pinned ? 1u : 0u;
        if (!pinned && array->localRefs == 0 && array->globalRefs == 0 &&
            array->elementsPinned == 0) {
            toFree = array->data;
            array->magic = 0;
            array->length = 0;
            array->capacity = 0;
            array->data = nullptr;
        }
    }
    mutexUnlock(&g_byteArrayMutex);
    if (toFree != nullptr) {
        std::free(toFree);
    }
}

const uint8_t* byteArrayBytes(uintptr_t handle, int32_t* outLength) {
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(handle);
    const uint8_t* data = nullptr;
    int32_t len = 0;
    if (array != nullptr && array->data != nullptr && array->length > 0) {
        data = array->data;
        len = array->length;
    }
    mutexUnlock(&g_byteArrayMutex);
    if (data == nullptr) {
        return nullptr;
    }
    if (outLength != nullptr) {
        *outLength = len;
    }
    return data;
}

uintptr_t jniNewByteArray(uintptr_t /*env*/, int32_t length) {
    ScopedJniTimer jniTimer;
    if (length < 0) {
        return 0;
    }
    if (static_cast<size_t>(length) > kMaxSingleByteArrayBytes) {
        rawLog("[jni] NewByteArray: length exceeds cap\n");
        return 0;
    }
    const size_t needed = (static_cast<size_t>(length) + 7u) & ~size_t{7};
    const size_t allocBytes = needed > 0 ? needed : 8u;
    uint8_t* newBuf = static_cast<uint8_t*>(std::calloc(1, allocBytes));
    if (newBuf == nullptr) {
        return 0;
    }

    uint8_t* evictedBuf = nullptr;
    FakeByteArray* chosen = nullptr;
    size_t chosenIndex = 0;

    mutexLock(&g_byteArrayMutex);
    // 1. Prefer a genuinely free slot (never wipes other live handles).
    for (size_t i = 0; i < kMaxByteArrays; ++i) {
        const size_t idx = (g_byteArrayCursor + i) % kMaxByteArrays;
        if (g_byteArrays[idx].magic == 0) {
            chosen = &g_byteArrays[idx];
            chosenIndex = idx;
            g_byteArrayCursor = (idx + 1) % kMaxByteArrays;
            break;
        }
    }
    // 2. If all slots are occupied, evict ONLY a single released/unpinned slot
    //    (never wiping the entire table at once).
    if (chosen == nullptr) {
        for (int pass = 0; pass < 3 && chosen == nullptr; ++pass) {
            for (size_t i = 0; i < kMaxByteArrays; ++i) {
                const size_t idx = (g_byteArrayCursor + i) % kMaxByteArrays;
                FakeByteArray& cand = g_byteArrays[idx];
                if (cand.pinned != 0 || cand.elementsPinned != 0) {
                    continue;
                }
                if (pass == 0 && (cand.globalRefs != 0 || cand.localRefs != 0)) {
                    continue;
                }
                if (pass == 1 && cand.globalRefs != 0) {
                    continue;
                }
                evictedBuf = cand.data;
                chosen = &cand;
                chosenIndex = idx;
                g_byteArrayCursor = (idx + 1) % kMaxByteArrays;
                break;
            }
        }
    }
    if (chosen == nullptr) {
        mutexUnlock(&g_byteArrayMutex);
        std::free(newBuf);
        return 0;
    }
    chosen->magic = kByteArrayMagic;
    chosen->length = length;
    chosen->capacity = static_cast<int32_t>(allocBytes);
    chosen->data = newBuf;
    chosen->localRefs = 1;
    chosen->globalRefs = 0;
    chosen->elementsPinned = 0;
    chosen->pinned = 0;
    mutexUnlock(&g_byteArrayMutex);

    if (evictedBuf != nullptr) {
        std::free(evictedBuf);
    }
    if (perCallLogAllow("NewByteArray")) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "NewByteArray",
                            static_cast<unsigned long long>(length),
                            static_cast<unsigned long long>(chosenIndex + 1));
    }
    return reinterpret_cast<uintptr_t>(chosen);
}

int32_t jniGetArrayLength(uintptr_t /*env*/, uintptr_t arrayHandle) {
    ScopedJniTimer jniTimer;
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(arrayHandle);
    const int32_t len = array != nullptr ? array->length : 0;
    mutexUnlock(&g_byteArrayMutex);
    return len;
}

uintptr_t jniGetByteArrayElements(uintptr_t /*env*/, uintptr_t arrayHandle,
                                  uintptr_t isCopy) {
    ScopedJniTimer jniTimer;
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(arrayHandle);
    if (array == nullptr) {
        mutexUnlock(&g_byteArrayMutex);
        return 0;
    }
    if (array->elementsPinned < 0xFFFEu) {
        ++array->elementsPinned;
    }
    const uintptr_t ptr = reinterpret_cast<uintptr_t>(array->data);
    mutexUnlock(&g_byteArrayMutex);
    if (isCopy != 0) {
        *reinterpret_cast<int32_t*>(isCopy) = 0;  // JNI_FALSE: direct pointer
    }
    return ptr;
}

void jniReleaseByteArrayElements(uintptr_t /*env*/, uintptr_t arrayHandle,
                                 uintptr_t /*elems*/, int32_t /*mode*/) {
    ScopedJniTimer jniTimer;
    uint8_t* toFree = nullptr;
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(arrayHandle);
    if (array != nullptr) {
        if (array->elementsPinned > 0) {
            --array->elementsPinned;
        }
        if (array->localRefs == 0 && array->globalRefs == 0 &&
            array->elementsPinned == 0 && array->pinned == 0) {
            toFree = array->data;
            array->magic = 0;
            array->length = 0;
            array->capacity = 0;
            array->data = nullptr;
        }
    }
    mutexUnlock(&g_byteArrayMutex);
    if (toFree != nullptr) {
        std::free(toFree);
    }
}

void jniGetByteArrayRegion(uintptr_t /*env*/, uintptr_t arrayHandle,
                           int32_t start, int32_t length, uintptr_t buf) {
    ScopedJniTimer jniTimer;
    if (buf == 0 || length <= 0 || start < 0) {
        return;
    }
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(arrayHandle);
    if (array != nullptr && array->data != nullptr &&
        static_cast<int64_t>(start) + length <= array->length) {
        uint8_t* destination = reinterpret_cast<uint8_t*>(buf);
        for (int32_t i = 0; i < length; ++i) {
            destination[i] = array->data[start + i];
        }
    }
    mutexUnlock(&g_byteArrayMutex);
}

void jniSetByteArrayRegion(uintptr_t /*env*/, uintptr_t arrayHandle,
                           int32_t start, int32_t length, uintptr_t buf) {
    ScopedJniTimer jniTimer;
    if (buf == 0 || length <= 0 || start < 0) {
        return;
    }
    mutexLock(&g_byteArrayMutex);
    FakeByteArray* array = asByteArrayLocked(arrayHandle);
    if (array != nullptr && array->data != nullptr &&
        static_cast<int64_t>(start) + length <= array->length) {
        const uint8_t* source = reinterpret_cast<const uint8_t*>(buf);
        for (int32_t i = 0; i < length; ++i) {
            array->data[start + i] = source[i];
        }
    }
    mutexUnlock(&g_byteArrayMutex);
}

struct JniFieldRecord {
    uint32_t magic;
    // The class the ID was resolved against. FindClass used to hand back one
    // shared singleton for every class, so a name-only key made `ascent` on
    // Font alias `ascent` on any other class and `width` alias the TextureInfo
    // field of the same name. Part D: the class is part of the identity.
    uintptr_t clazz;
    char name[40];
};
constexpr uint32_t kJniFieldMagic = 0x52523346; // RR3F
constexpr size_t kMaxJniFields = 128;
constexpr size_t kJniFieldHashSlots = 256;  // power of two
JniFieldRecord g_jniFields[kMaxJniFields]{};
uint16_t g_jniFieldHash[kJniFieldHashSlots]{};  // 0=empty, idx+1=occupied
size_t g_jniFieldCount = 0;

struct JniStringHandle {
    uint32_t magic;
    char value[2048];
};

constexpr uint32_t kJniStringMagic = 0x52523353; // RR3S
// The value is 2048 bytes (~680 CJK characters) so long Chinese paragraphs
// and descriptions are never truncated. The ring holds 1024 entries indexed
// by a 4096-slot open-addressing hash table for O(1) interning.
constexpr size_t kMaxJniStrings = 4096;
constexpr size_t kJniStringHashSlots = 8192;  // power of two
JniStringHandle g_fakeStringObject{kJniStringMagic, {0}};
JniStringHandle g_jniStrings[kMaxJniStrings]{};
uint64_t g_jniStringHashes[kMaxJniStrings]{};
uint16_t g_jniStringLens[kMaxJniStrings]{};
int16_t g_jniStringHash[kJniStringHashSlots]{};  // 0=empty, -1=tombstone, idx+1=occupied
size_t g_jniStringCount = 0;
size_t g_jniStringCursor = 0;
size_t g_jniStringTombstones = 0;
Mutex g_jniStringMutex{};

bool isJniStringTableAddress(uintptr_t address) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_jniStrings[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_jniStrings[kMaxJniStrings]);
    return address >= start && address < end;
}

struct JniMethodRecord {
    uint32_t magic;
    uintptr_t clazz;
    bool isStatic;
    char name[64];
    char signature[128];
};

constexpr uint32_t kJniMethodMagic = 0x5252334d; // RR3M

// RAISED 256 -> 1024 on 2026-10-21, with a measurement behind it.
//
// The guest binds its JNI methods with GetMethodID/GetStaticMethodID and keeps
// the handle it was given, handing it back on every call. Replaying the JNI
// trace of Eden archive 20261021-044636-eden-cloudresp2 (.build/cc_jni_replay.py
// against that archive's eden_log.txt.tail) gives 265 DISTINCT
// (class, name, static) bindings in ONE run, and the Cloudcell HttpRequest
// block lands exactly on the old cap:
//
//     <init>      255th distinct binding
//     init        256th distinct binding
//     addHeader   257th  -> refused
//
// rememberJniMethod() answered the overflow with the shared &g_fakeMethodId
// sentinel. findJniMethod() cannot resolve that id, so jniMethodName() returned
// null and jniCallVoidMethodV() returned BEFORE the ManagedMethod dispatch.
// The guest's init() therefore never reached
// jni_compat/classes/cc_http_request.cpp, the fake login response never fired,
// the account manager's device id stayed 0, and the guest looped on
// "CC: Invalid DeviceId!".
//
// Eviction is not an option: the guest caches the handle and hands it back, so
// an id whose identity changes breaks the call it was issued for. The table
// only grows.
constexpr size_t kMaxJniMethods = 1024;
constexpr size_t kJniMethodHashSlots = 2048;  // power of two
JniMethodRecord g_jniMethods[kMaxJniMethods]{};
uint16_t g_jniMethodHash[kJniMethodHashSlots]{};  // 0=empty, idx+1=occupied
size_t g_jniMethodCount = 0;
Mutex g_jniMetaMutex{};

// className() is defined further down, next to the class table. Forward
// declared here because rememberJniMethod() needs it to name the class it is
// refusing to record.
const char* className(uintptr_t handle);

// Short, allocation-free description of what a JNI call handed back, so a stub
// returning a dummy where the engine wanted a real Surface/Context/window
// handle is visible in the log instead of inferred. The shapes that matter are
// null, a zero/small integer, the three shared fakes, and a real heap pointer.
bool isNamedObject(uintptr_t handle);
// Defined with the class table further down; declared here so the shape
// reporter can recognise a per-name class handle as a jclass.
bool isClassHandle(uintptr_t handle);
const char* jniShape(uintptr_t value, bool isString) {
    if (value == 0) {
        return "null";
    }
    if (value == reinterpret_cast<uintptr_t>(&g_fakeObjectObject)) {
        return "jobject-fake";
    }
    if (value == reinterpret_cast<uintptr_t>(&g_fakeClassObject) ||
        isClassHandle(value)) {
        return "jclass-fake";
    }
    if (value == reinterpret_cast<uintptr_t>(&g_fakeStringObject)) {
        return "jstring-fake";
    }
    if (isNamedObject(value)) {
        return "jobject-named";
    }
    if (value < 0x10000) {
        return "small-int";
    }
    return isString ? "jstring-heap" : "jobject-heap";
}

char g_emptyUtfString[1] = {0};

// MainActivity.m_gameState. Java onCreate/onStart/onResume set 1/2/3; the
// native lifecycle we drive must keep the same values so GLRenderer's
// getGameState()==5 skip and the guest's own state gates see a running app.
// Storage error uses 5; 4/6 appear in pause/stop paths.
int32_t g_gameState = 0;

// ---- stub table: one distinct function per slot so the index is known ----

template <uint32_t Slot>
void* jniSlotStub() {
    g_jniLastSlot = Slot;
    ++g_jniUnhandledCalls;
    ++g_jniSlotHits[Slot];
    return nullptr;
}

using JniFn = void* (*)();

template <size_t... Indices>
std::array<JniFn, sizeof...(Indices)> makeStubTable(std::index_sequence<Indices...>) {
    return {(&jniSlotStub<static_cast<uint32_t>(Indices)>)...};
}

const std::array<JniFn, kJniSlotCount> g_stubTable =
    makeStubTable(std::make_index_sequence<kJniSlotCount>{});

// ---- implemented slots -------------------------------------------------

// Small helpers must not touch host TLS: no stdio/malloc. strlen-equivalent
// is inline so the debug log can carry method names without newlib.

size_t rawStrlen(const char* text) {
    size_t length = 0;
    while (text[length] != '\0' && length < 192) {
        ++length;
    }
    return length;
}

void rawLog(const char* text) {
    if (text != nullptr) {
        svcOutputDebugString(text, rawStrlen(text));
    }
}

bool rawEquals(const char* left, const char* right) {
    if (left == nullptr || right == nullptr) {
        return left == right;
    }
    size_t index = 0;
    while (index < 192 && left[index] == right[index]) {
        if (left[index] == '\0') {
            return true;
        }
        ++index;
    }
    return false;
}

void rawCopy(char* destination, size_t capacity, const char* source) {
    if (destination == nullptr || capacity == 0) {
        return;
    }
    size_t index = 0;
    if (source != nullptr) {
        while (index + 1 < capacity && index < 192 && source[index] != '\0') {
            destination[index] = source[index];
            ++index;
        }
    }
    destination[index] = '\0';
}

uint64_t rawHashString(const char* text, uint64_t seed = 14695981039346656037ULL) {
    uint64_t h = seed;
    if (text != nullptr) {
        size_t i = 0;
        while (i < 192 && text[i] != '\0') {
            h ^= static_cast<uint8_t>(text[i]);
            h *= 1099511628211ULL;
            ++i;
        }
    }
    return h;
}

uint64_t mixHashU64(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
    h ^= (h >> 33);
    return h;
}

uintptr_t rememberJniField(uintptr_t clazz, const char* name, bool* createdOut = nullptr) {
    if (createdOut != nullptr) {
        *createdOut = false;
    }
    const uint64_t h = rawHashString(name, mixHashU64(14695981039346656037ULL, clazz));
    const size_t mask = kJniFieldHashSlots - 1;
    mutexLock(&g_jniMetaMutex);
    size_t slot = static_cast<size_t>(h) & mask;
    for (size_t probe = 0; probe < kJniFieldHashSlots; ++probe) {
        const uint16_t entry = g_jniFieldHash[slot];
        if (entry == 0) {
            break;
        }
        const size_t index = static_cast<size_t>(entry - 1);
        if (g_jniFields[index].magic == kJniFieldMagic &&
            g_jniFields[index].clazz == clazz &&
            rawEquals(g_jniFields[index].name, name)) {
            mutexUnlock(&g_jniMetaMutex);
            return reinterpret_cast<uintptr_t>(&g_jniFields[index]);
        }
        slot = (slot + 1) & mask;
    }
    if (g_jniFieldCount >= kMaxJniFields) {
        mutexUnlock(&g_jniMetaMutex);
        return reinterpret_cast<uintptr_t>(&g_fakeFieldId);
    }
    const size_t idx = g_jniFieldCount++;
    JniFieldRecord& field = g_jniFields[idx];
    field.magic = kJniFieldMagic;
    field.clazz = clazz;
    rawCopy(field.name, sizeof(field.name), name);
    g_jniFieldHash[slot] = static_cast<uint16_t>(idx + 1);
    mutexUnlock(&g_jniMetaMutex);
    if (createdOut != nullptr) {
        *createdOut = true;
    }
    return reinterpret_cast<uintptr_t>(&field);
}

const char* jniFieldName(uintptr_t fieldId) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_jniFields[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_jniFields[g_jniFieldCount]);
    if (fieldId < start || fieldId >= end ||
        (fieldId - start) % sizeof(JniFieldRecord) != 0) {
        return nullptr;
    }
    const JniFieldRecord* field = reinterpret_cast<const JniFieldRecord*>(fieldId);
    return field->magic == kJniFieldMagic ? field->name : nullptr;
}

void uploadPlaceholderTexture(GLuint texture) {
    ::glBindTexture(GL_TEXTURE_2D, texture);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    constexpr int32_t kSize = 64;
    unsigned char pixels[kSize * kSize * 4];
    for (int32_t y = 0; y < kSize; ++y) {
        for (int32_t x = 0; x < kSize; ++x) {
            const bool dark = ((x / 8) + (y / 8)) % 2 == 0;
            unsigned char* p = &pixels[(y * kSize + x) * 4];
            p[0] = static_cast<unsigned char>(dark ? 40 : 220);
            p[1] = static_cast<unsigned char>(dark ? 40 : 80);
            p[2] = static_cast<unsigned char>(dark ? 40 : 200);
            p[3] = 255;
        }
    }
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kSize, kSize, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, pixels);
}

uintptr_t makeTextureInfoHandle() {
    GLuint texture = 0;
    ::glGenTextures(1, &texture);
    if (texture != 0) {
        uploadPlaceholderTexture(texture);
    }
    mutexLock(&g_textureInfoMutex);
    if (g_textureInfoCount >= kMaxTextureInfos) {
        g_textureInfoCount = 0;
    }
    FakeTextureInfo& info = g_textureInfos[g_textureInfoCount++];
    const size_t slotCount = g_textureInfoCount;
    info.magic = kTextureInfoMagic;
    info.texId = static_cast<int32_t>(texture);
    info.width = 64;
    info.height = 64;
    info.texWidth = 64;
    info.texHeight = 64;
    mutexUnlock(&g_textureInfoMutex);
    if (perCallLogAllow("load-texture")) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "load-texture", static_cast<unsigned long long>(texture),
                            static_cast<unsigned long long>(slotCount));
    }
    return reinterpret_cast<uintptr_t>(&info);
}

// Decode a real PNG from guest memory and upload it as an RGBA texture.
// Falls back to the 64x64 checker placeholder on any failure.
uintptr_t makeTextureInfoFromPng(const uint8_t* bytes, size_t size) {
    PngDecodeSession session{};
    if (!pngDecodeBegin(&session, bytes, size)) {
        rawLog("[jni] loadTextureFromMemory: PNG decode failed -> placeholder\n");
        if (perCallLogAllow("load-texture-badpng")) {
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "load-texture-badpng",
                                static_cast<unsigned long long>(size), 0);
        }
        return makeTextureInfoHandle();
    }

    GLuint texture = 0;
    ::glGenTextures(1, &texture);
    if (texture == 0) {
        return makeTextureInfoHandle();
    }
    ::glBindTexture(GL_TEXTURE_2D, texture);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                   static_cast<GLsizei>(session.width),
                   static_cast<GLsizei>(session.height), 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, nullptr);

    uint8_t row[rr3::kPngMaxDimension * 4];
    for (uint32_t y = 0; y < session.height; ++y) {
        bool done = false;
        if (!pngDecodeNextRow(&session, row, &done) || done) {
            rawLog("[jni] loadTextureFromMemory: row decode failed -> placeholder\n");
            ::glDeleteTextures(1, &texture);
            return makeTextureInfoHandle();
        }
        ::glTexSubImage2D(GL_TEXTURE_2D, 0, 0, static_cast<GLint>(y),
                          static_cast<GLsizei>(session.width), 1, GL_RGBA,
                          GL_UNSIGNED_BYTE, row);
    }

    mutexLock(&g_textureInfoMutex);
    if (g_textureInfoCount >= kMaxTextureInfos) {
        g_textureInfoCount = 0;
    }
    FakeTextureInfo& info = g_textureInfos[g_textureInfoCount++];
    info.magic = kTextureInfoMagic;
    info.texId = static_cast<int32_t>(texture);
    info.width = static_cast<int32_t>(session.width);
    info.height = static_cast<int32_t>(session.height);
    info.texWidth = static_cast<int32_t>(session.width);
    info.texHeight = static_cast<int32_t>(session.height);
    mutexUnlock(&g_textureInfoMutex);
    if (perCallLogAllow("load-texture-png")) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "load-texture-png", static_cast<unsigned long long>(texture),
                            (static_cast<unsigned long long>(session.width) << 16) |
                                session.height);
    }
    return reinterpret_cast<uintptr_t>(&info);
}

// CallStaticObjectMethodV path for loadTextureFromMemory(byte[], int).
// Reads the jbyteArray handle and jint length from the guest va_list; if the
// handle cannot be resolved, falls back to the placeholder with a breadcrumb.
uintptr_t loadTextureFromMemoryArgs(void* args) {
    if (args == nullptr) {
        rawLog("[jni] loadTextureFromMemory: null va_list -> placeholder\n");
        if (perCallLogAllow("load-texture-noargs")) {
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "load-texture-noargs", 0, 0);
        }
        return makeTextureInfoHandle();
    }
    va_list* vap = reinterpret_cast<va_list*>(args);
    void* handle = va_arg(*vap, void*);
    int length = va_arg(*vap, int);
    int32_t byteLength = 0;
    const uint8_t* bytes = byteArrayBytes(reinterpret_cast<uintptr_t>(handle),
                                          &byteLength);
    if (bytes == nullptr || byteLength <= 0) {
        rawLog("[jni] loadTextureFromMemory: unreadable byte[] -> placeholder\n");
        if (perCallLogAllow("load-texture-badarray")) {
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "load-texture-badarray",
                                static_cast<unsigned long long>(length),
                                reinterpret_cast<unsigned long long>(handle));
        }
        return makeTextureInfoHandle();
    }
    if (length > 0 && length < byteLength) {
        byteLength = length;  // trust the explicit length when smaller
    }
    return makeTextureInfoFromPng(bytes, static_cast<size_t>(byteLength));
}

JniMethodRecord* findJniMethod(uintptr_t methodId) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_jniMethods[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_jniMethods[g_jniMethodCount]);
    if (methodId < start || methodId >= end ||
        (methodId - start) % sizeof(JniMethodRecord) != 0) {
        return nullptr;
    }
    JniMethodRecord* method = reinterpret_cast<JniMethodRecord*>(methodId);
    return method->magic == kJniMethodMagic ? method : nullptr;
}

uintptr_t rememberJniMethod(uintptr_t clazz, const char* name,
                            const char* signature, bool isStatic,
                            bool* createdOut = nullptr) {
    if (createdOut != nullptr) {
        *createdOut = false;
    }
    uint64_t h = mixHashU64(14695981039346656037ULL, clazz ^ (isStatic ? 1ULL : 0ULL));
    h = rawHashString(name, h);
    h = rawHashString(signature, h ^ 0xFFULL);
    const size_t mask = kJniMethodHashSlots - 1;
    mutexLock(&g_jniMetaMutex);
    size_t slot = static_cast<size_t>(h) & mask;
    for (size_t probe = 0; probe < kJniMethodHashSlots; ++probe) {
        const uint16_t entry = g_jniMethodHash[slot];
        if (entry == 0) {
            break;
        }
        const size_t index = static_cast<size_t>(entry - 1);
        const JniMethodRecord& method = g_jniMethods[index];
        if (method.clazz == clazz && method.isStatic == isStatic &&
            rawEquals(method.name, name) && rawEquals(method.signature, signature)) {
            mutexUnlock(&g_jniMetaMutex);
            return reinterpret_cast<uintptr_t>(&g_jniMethods[index]);
        }
        slot = (slot + 1) & mask;
    }
    if (g_jniMethodCount >= kMaxJniMethods) {
        const size_t countNow = g_jniMethodCount;
        mutexUnlock(&g_jniMetaMutex);
        // Loud, because the sentinel below is indistinguishable from a real id
        // at the call site: findJniMethod() cannot resolve it, the caller
        // returns before it can dispatch, and the guest's call simply never
        // arrives. A silent overflow is exactly the defect this file already
        // paid for once, and it cost the whole Cloudcell login.
        static unsigned s_overflowLines = 0;
        if (s_overflowLines < 8) {
            ++s_overflowLines;
            const char* cls = className(clazz);
            char details[256];
            __builtin_snprintf(details, sizeof(details),
                               "REFUSED class=%s name=%s sig=%s count=%u limit=%u",
                               cls != nullptr ? cls : "(sentinel)",
                               name != nullptr ? name : "(null)",
                               signature != nullptr ? signature : "(null)",
                               (unsigned)countNow,
                               (unsigned)kMaxJniMethods);
            guestViewWideLog("jni-method-overflow",
                             static_cast<unsigned long long>(countNow),
                             static_cast<unsigned long long>(clazz), details);
        }
        return reinterpret_cast<uintptr_t>(&g_fakeMethodId);
    }
    const size_t idx = g_jniMethodCount++;
    JniMethodRecord& method = g_jniMethods[idx];
    method.magic = kJniMethodMagic;
    method.clazz = clazz;
    method.isStatic = isStatic;
    rawCopy(method.name, sizeof(method.name), name);
    rawCopy(method.signature, sizeof(method.signature), signature);
    g_jniMethodHash[slot] = static_cast<uint16_t>(idx + 1);
    mutexUnlock(&g_jniMetaMutex);
    if (createdOut != nullptr) {
        *createdOut = true;
    }
    return reinterpret_cast<uintptr_t>(&method);
}

const char* jniMethodName(uintptr_t methodId) {
    const JniMethodRecord* method = findJniMethod(methodId);
    return method != nullptr ? method->name : nullptr;
}

bool jniMethodReturnsString(uintptr_t methodId) {
    const JniMethodRecord* method = findJniMethod(methodId);
    if (method == nullptr) {
        return false;
    }
    const char* close = method->signature;
    while (*close != '\0' && *close != ')') {
        ++close;
    }
    return *close == ')' && rawEquals(close + 1, "Ljava/lang/String;");
}

// ---------------------------------------------------------------------------
// Per-class identity, and the Font object behind it.
//
// FindClass used to ignore its name and return the one &g_fakeClassObject for
// every class. That single choice cost three things the guest could not work
// around, and all three are fixed here by giving each distinct class name its
// own stable handle:
//
//   1. NewObjectV could not tell a Font apart from anything else, so the
//      receiver of every object method was the same &g_fakeObjectObject.
//   2. GetMethodID/rememberJniMethod deduped on (clazz, name, sig) with clazz
//      constant, so <init> on Font aliased <init> on any other class.
//   3. GetIntField/GetFloatField/GetObjectField had no way to tell a Font
//      metric from a TextureInfo field of the same name.
//
// The handles are stable (the guest stores them and hands them back), which is
// the same requirement namedObjectFor documents for the getComponent table.
// ---------------------------------------------------------------------------

struct FakeClass {
    uint32_t magic; // 'CLSS'
    char name[96];
};

constexpr uint32_t kFakeClassMagic = 0x53534C43;  // CLSS

// RAISED 32 -> 256 on 2026-10-19, with a measurement behind it.
//
// MEASURED on archive 20261019-100814-ccjni01: the guest issues 16,230
// FindClass calls for 34 DISTINCT class names in a 300 s run, and the first
// 34 in first-seen order end at exactly:
//
//     #31  com/firemonkeys/cloudcellapi/FacebookWorker
//     #32  com/firemonkeys/cloudcellapi/GooglePlayWorker   <-- overflowed the old 32
//     #33  com/firemonkeys/cloudcellapi/HttpRequest       <-- overflowed the old 32
//
// So the old capacity dropped the two classes off the end by a margin of one.
// AndroidAccountManager (#27) and FacebookWorker (#31) still fit and still
// resolve by name; HttpRequest -- the class behind the load-bar blocker -- did
// not.
//
// Overflow used to return &g_fakeClassObject, the same sentinel every other
// unanswered class gets. That is the worst possible failure shape here: the
// guest could not tell two different classes apart, but nothing in the host
// said so. Six of the sixteen void calls in that run logged class=(none) for
// exactly this reason. 256 leaves ~7x headroom over what is actually observed;
// the counter below is what catches the next overflow, because a silent alias
// reads exactly like a class the guest never asked for.
constexpr size_t kMaxFakeClasses = 256;
constexpr size_t kFakeClassHashSlots = 512;  // power of two
std::atomic<size_t> g_fakeClassOverflow{0};
FakeClass g_fakeClasses[kMaxFakeClasses]{};
uint16_t g_fakeClassHash[kFakeClassHashSlots]{};  // 0=empty, idx+1=occupied
size_t g_fakeClassCount = 0;

// The one class this file answers by name. Matched against the tail of the
// FindClass argument so the slash form the guest logs
// ("com/firemint/realracing/Font") and a bare "Font" both resolve.
const char kFontClassTail[] = "firemint/realracing/Font";

bool nameIsFontClass(const char* name) {
    if (name == nullptr) {
        return false;
    }
    // rawEquals is a bounded walk from the front; the guest may pass either
    // "com/firemint/realracing/Font" or a plain "Font", so match the tail.
    const size_t nameLength = rawStrlen(name);
    const size_t tailLength = rawStrlen(kFontClassTail);
    if (nameLength < tailLength) {
        return rawEquals(name, "Font");
    }
    size_t index = 0;
    while (index < tailLength) {
        if (name[nameLength - tailLength + index] != kFontClassTail[index]) {
            return false;
        }
        ++index;
    }
    return true;
}

// Stable handle per class name. Falls back to the shared sentinel when the
// name is absent or the table is full: aliasing every overflow class onto one
// record is the old behaviour, so a full table degrades to the bug instead of
// inventing an identity that never existed.
uintptr_t classHandleFor(const char* name, bool* createdOut = nullptr) {
    if (createdOut != nullptr) {
        *createdOut = false;
    }
    if (name == nullptr || name[0] == '\0') {
        registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeClassObject),
                           "classHandleFor/empty-sentinel");
        return reinterpret_cast<uintptr_t>(&g_fakeClassObject);
    }
    const uint64_t h = rawHashString(name);
    const size_t mask = kFakeClassHashSlots - 1;
    mutexLock(&g_jniMetaMutex);
    size_t slot = static_cast<size_t>(h) & mask;
    for (size_t probe = 0; probe < kFakeClassHashSlots; ++probe) {
        const uint16_t entry = g_fakeClassHash[slot];
        if (entry == 0) {
            break;
        }
        const size_t index = static_cast<size_t>(entry - 1);
        if (g_fakeClasses[index].magic == kFakeClassMagic &&
            rawEquals(g_fakeClasses[index].name, name)) {
            mutexUnlock(&g_jniMetaMutex);
            return reinterpret_cast<uintptr_t>(&g_fakeClasses[index]);
        }
        slot = (slot + 1) & mask;
    }
    if (g_fakeClassCount >= kMaxFakeClasses) {
        const size_t countNow = g_fakeClassCount;
        mutexUnlock(&g_jniMetaMutex);
        const size_t overflow = ++g_fakeClassOverflow;
        if (overflow <= 4) {
            char details[192];
            __builtin_snprintf(details, sizeof(details),
                               "class table full at %u entries; %s aliased to the "
                               "shared sentinel (overflow #%u)",
                               (unsigned)kMaxFakeClasses, name,
                               (unsigned)overflow);
            guestViewWideLog("jni-fakeclass-overflow", (unsigned long long)overflow,
                             (unsigned long long)countNow, details);
        }
        return reinterpret_cast<uintptr_t>(&g_fakeClassObject);
    }
    const size_t idx = g_fakeClassCount++;
    FakeClass& record = g_fakeClasses[idx];
    record.magic = kFakeClassMagic;
    rawCopy(record.name, sizeof(record.name), name);
    g_fakeClassHash[slot] = static_cast<uint16_t>(idx + 1);
    mutexUnlock(&g_jniMetaMutex);
    if (createdOut != nullptr) {
        *createdOut = true;
    }
    registerHostHandle(reinterpret_cast<uintptr_t>(&record), "classHandleFor/new");
    return reinterpret_cast<uintptr_t>(&record);
}

bool isFakeClassTableAddress(uintptr_t address) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_fakeClasses[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_fakeClasses[kMaxFakeClasses]);
    return address >= start && address < end;
}

const char* className(uintptr_t handle) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_fakeClasses[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_fakeClasses[g_fakeClassCount]);
    if (handle < start || handle >= end ||
        (handle - start) % sizeof(FakeClass) != 0) {
        return nullptr;
    }
    const FakeClass* record = reinterpret_cast<const FakeClass*>(handle);
    return record->magic == kFakeClassMagic ? record->name : nullptr;
}

bool isClassHandle(uintptr_t handle) {
    return className(handle) != nullptr;
}

// The Font class handle, or 0 when the guest never asked for it. Used so the
// per-slot Font branches key on the class the guest actually named rather than
// on a hardcoded address.
uintptr_t fontClassHandle() {
    if (g_fakeClassCount == 0) {
        return 0;
    }
    for (size_t index = 0; index < g_fakeClassCount; ++index) {
        if (g_fakeClasses[index].magic == kFakeClassMagic &&
            nameIsFontClass(g_fakeClasses[index].name)) {
            return reinterpret_cast<uintptr_t>(&g_fakeClasses[index]);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// RegisterNatives: the guest's own native-method table.
//
// MEASURED 2026-10-20, archive 20261020-134823-eden-dlprobe2:
//
//  * Every "[jni] ..." line in Eden's log is THIS file's output. jniFindClass
//    (below) writes exactly "[jni] FindClass <name>" through rawLog ->
//    svcOutputDebugString, and the run's 27 distinct class names have that
//    spelling -- so those lookups were answered by the port's own class
//    table, not by a VM behind the emulator.
//  * There is no second JNI path. Eden is a Switch emulator and has no JVM;
//    the port never calls JNI_CreateJavaVM; and jni_compat/jni.cpp's
//    jnienv_funcs is reachable only through that file's own fake JavaVM,
//    while the guest's JNIEnv is the g_jniTable below.
//
// The Java side of a native-bound class IS this port, then, and a registration
// that is thrown away is a registration that can never be called. Before this
// change g_jniTable[215] was jniReturnZero, so the guest's seven exported
// Java_csdk_glucentralservices_eventbus_ServerEventBus_* symbols -- the ones
// the guest's own .data table at raw 0x1f8ae88 points at -- were dropped on
// the floor and the guest's csdk could not be reached at all.
//
// The table is recorded so the host can call into the guest exactly the way
// the Java side would: a static native is jlong (*)(JNIEnv*, jclass).
// ---------------------------------------------------------------------------

// The JNINativeMethod the guest passes: {name, signature, fnPtr}.
struct GuestNativeMethod {
    const char* name;
    const char* signature;
    void* fn;
};

constexpr size_t kMaxJniNativeBindings = 64;
Mutex g_jniNativeBindingsMutex{};
JniNativeBinding g_jniNativeBindings[kMaxJniNativeBindings]{};
size_t g_jniNativeBindingCount = 0;
bool g_jniNativeBindingOverflow = false;

// The registration's own clock, in milliseconds since boot. 0 = never.
std::atomic<uint64_t> g_jniNativeRegisteredAtMs{0};
std::atomic<bool> g_jniJavaSideStarted{false};

// How long after the registration the Java side runs.
//
// The guest's JNI traffic is over by t=33.6 s in the baseline run: the last
// "[jni]" line in Eden's log is at 33.588 s of a 223 s run. The delay
// therefore has to fit inside that window or the Java side never runs at
// all. Two seconds is long enough for the csdk's own initialisation -- whose
// last act is the registration -- to be over, and short enough to still fire.
constexpr uint64_t kJavaSideDelayMs = 2000;

// The Java side runs on its own thread, with its own guest TLS.
//
// WHY A SEPARATE THREAD
// ---------------------
// The Java side calls back INTO the guest (shared(), globalToken(),
// getMIDHandleEvent()). Running that on the thread that is inside the
// guest's own csdk initialisation -- the thread that has just registered the
// natives -- risks a SELF-deadlock: the csdk's shared-bus lock is a plain,
// non-recursive mutex, and re-entering the csdk on the thread that holds it
// would hang the guest outright.
//
// A separate thread turns that into an ordinary wait: the init thread keeps
// running and releases the lock, and the Java side proceeds. If it still
// cannot proceed, the run keeps going and the log says so -- the absence of
// the "java-side end" line is then the evidence, and the guest's frames keep
// coming either way.
// 256 KiB (matching kHostMinimumStackSize in pthread_bridge.cpp): this thread
// enters GuestTlsScope and runs guest JNI callbacks, which can call into
// guest filesystem shims (Resolution + path buffers) alongside guest frames.
constexpr uint32_t kJavaSideThreadStackSize = 0x40000;
constexpr int kJavaSideThreadPriority = 0x3B;

void jniJavaSideWorker(void* opaque) {
    (void)opaque;
    GuestTlsScope tlsScope;
    if (!tlsScope.active()) {
        rawLog("[jni] eventbus: java-side thread could not install the guest TLS\n");
        return;
    }
    csdkEventBusJavaSideRun();
}

// Starts the Java side, once, when the delay has elapsed.
//
// Called from a JNI call, so it runs on the guest's own thread with the
// guest TLS installed -- but it only STARTS a thread; the guest is called
// from that thread, not from here.
void jniNativeJavaSideTick() {
    const uint64_t registeredAt = g_jniNativeRegisteredAtMs.load(std::memory_order_acquire);
    if (g_jniJavaSideStarted.load(std::memory_order_acquire) || registeredAt == 0) {
        return;
    }
    const uint64_t freq = armGetSystemTickFreq();
    if (freq == 0) {
        return;
    }
    const uint64_t now = armGetSystemTick() * 1000ULL / freq;
    if (now < registeredAt + kJavaSideDelayMs) {
        return;
    }
    if (g_jniJavaSideStarted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    static Thread g_jniJavaSideThread;
    s32 targetCore = -2;
    u64 allowedMask = 0;
    if (R_SUCCEEDED(svcGetInfo(&allowedMask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) {
        if ((allowedMask & (1ULL << 1)) != 0) targetCore = 1;
        else if ((allowedMask & (1ULL << 2)) != 0) targetCore = 2;
    }
    if (R_FAILED(threadCreate(&g_jniJavaSideThread, jniJavaSideWorker, nullptr,
                              nullptr, kJavaSideThreadStackSize,
                              kJavaSideThreadPriority,
                              targetCore))) {
        rawLog("[jni] eventbus: java-side threadCreate failed\n");
        return;
    }
    const u64 secondaryAppMask = allowedMask & 0x6ULL;
    if (targetCore >= 0 && secondaryAppMask != 0) {
        svcSetThreadCoreMask(g_jniJavaSideThread.handle, targetCore, static_cast<u32>(secondaryAppMask));
    }
    threadStart(&g_jniJavaSideThread);
    rawLog("[jni] eventbus: java-side thread started\n");
}

// RegisterNatives: the guest binds its own native methods to a Java class.
//
// The class handle is one of ours (classHandleFor gave it out), so the class
// name is known; the methods are the guest's own function pointers. Both are
// recorded, and one line is written so a run can say what was bound.
uintptr_t jniRegisterNatives(uintptr_t env, uintptr_t clazz, const void* methods,
                             int32_t count) {
    ScopedJniTimer jniTimer;
    if (methods == nullptr || count <= 0) {
        return static_cast<uintptr_t>(-1);  // JNI_ERR
    }
    const GuestNativeMethod* table =
        static_cast<const GuestNativeMethod*>(methods);
    const char* classText = className(clazz);
    const char* classLabel = classText != nullptr ? classText : "(unknown)";

    size_t recorded = 0;
    const GuestNativeMethod* first = nullptr;
    bool overflowed = false;
    mutexLock(&g_jniNativeBindingsMutex);
    for (int32_t index = 0; index < count; ++index) {
        const GuestNativeMethod& method = table[index];
        if (method.name == nullptr) {
            continue;
        }
        if (first == nullptr) {
            first = &method;
        }
        if (g_jniNativeBindingCount >= kMaxJniNativeBindings) {
            g_jniNativeBindingOverflow = true;
            overflowed = true;
            continue;
        }
        JniNativeBinding& binding = g_jniNativeBindings[g_jniNativeBindingCount++];
        binding.className = classLabel;
        binding.name = method.name;
        binding.signature = method.signature;
        binding.fn = reinterpret_cast<uintptr_t>(method.fn);
        binding.clazz = clazz;
        binding.env = env;
        ++recorded;
    }
    overflowed = g_jniNativeBindingOverflow;
    mutexUnlock(&g_jniNativeBindingsMutex);

    char details[288];
    __builtin_snprintf(
        details, sizeof(details),
        "class=%s methods=%d recorded=%u first=%s%s%s fn=%p overflow=%d",
        classLabel, static_cast<int>(count), static_cast<unsigned>(recorded),
        first != nullptr ? first->name : "?",
        first != nullptr && first->signature != nullptr ? ":" : "",
        first != nullptr && first->signature != nullptr ? first->signature : "",
        first != nullptr ? first->fn : nullptr,
        overflowed ? 1 : 0);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "jni-regnatives",
                        static_cast<unsigned long long>(count), clazz, details);
    rawLog("[jni] RegisterNatives ");
    rawLog(classLabel);
    rawLog("\n");

    if (g_jniNativeRegisteredAtMs.load(std::memory_order_acquire) == 0) {
        const uint64_t freq = armGetSystemTickFreq();
        const uint64_t nowMs = freq != 0 ? armGetSystemTick() * 1000ULL / freq : 0;
        uint64_t expected = 0;
        g_jniNativeRegisteredAtMs.compare_exchange_strong(expected, nowMs,
                                                          std::memory_order_acq_rel);
    }
    return 0;  // JNI_OK
}

// UnregisterNatives: the guest drops the bindings for a class.
uintptr_t jniUnregisterNatives(uintptr_t /*env*/, uintptr_t clazz) {
    ScopedJniTimer jniTimer;
    const char* classText = className(clazz);
    const char* classLabel = classText != nullptr ? classText : "(unknown)";
    size_t removed = 0;
    mutexLock(&g_jniNativeBindingsMutex);
    for (size_t index = 0; index < g_jniNativeBindingCount;) {
        if (g_jniNativeBindings[index].clazz == clazz) {
            g_jniNativeBindings[index] =
                g_jniNativeBindings[g_jniNativeBindingCount - 1];
            --g_jniNativeBindingCount;
            ++removed;
            continue;
        }
        ++index;
    }
    mutexUnlock(&g_jniNativeBindingsMutex);
    char details[128];
    __builtin_snprintf(details, sizeof(details),
                       "class=%s removed=%u", classLabel,
                       static_cast<unsigned>(removed));
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "jni-unregnatives", static_cast<unsigned long long>(removed),
                        clazz, details);
    return 0;  // JNI_OK
}

// ---- Font state -----------------------------------------------------------
//
// Synthetic but self-consistent metrics for com.firemint.realracing.Font at
// 48 px, kept as the FALLBACK for a face that cannot be opened.
//
// THE SIGNS ARE THE GAME'S, NOT FreeType's.
//
// Android's Paint.FontMetrics is documented as: ascent and top NEGATIVE,
// descent and bottom POSITIVE, leading POSITIVE.  Font.java (reverse/java/
// sources/com/firemint/realracing/Font.java:80-88) stores
//
//     this.ascent  = -fontMetrics.ascent;   -> POSITIVE, px above the baseline
//     this.descent =  fontMetrics.descent;   -> POSITIVE, px below the baseline
//     this.height  =  this.ascent + this.descent;
//     this.top     = -fontMetrics.top;      -> POSITIVE
//     this.bottom  =  fontMetrics.bottom;   -> POSITIVE
//     this.leading =  fontMetrics.leading;   -> POSITIVE
//
// The port used to answer DESCENT = -9 here, which made height 39 + (-9) = 30
// instead of 48, and made the guest size its labels against a font that was
// 38% shorter than the one the paragraph was laid out with.
//
// The values themselves come from r3_symbols.ttf's hhea at 48 px (scale =
// 48 / 2048 = 0.0234375 px/unit):
//   ascent   = ceil (1664 u * 0.0234375) = ceil(39.00)  =  39   (0.8125 em)
//   descent  = ceil ( 384 u * 0.0234375) = ceil( 9.00)  =   9   (0.1875 em)
//   height   = ascent + descent            =  39 + 9     =  48   (Font.java:85
//              assigns exactly this, so height == ascent+descent by
//              construction)
//   top      =  40  ( >= ascent 39, one px of font-box overshoot )
//   bottom   =  11  ( >= descent 9 )
//   leading  =   6  ( lineGap 256 u, the space between successive line boxes )
//
// The glyph box, from the same getTextBounds/getTextWidths pair Font.java calls:
//   glyphOffY    = 39   (ink top sits on the ascent line: -rect.top)
//   glyphHeight  = 35   (ink bottom 4 px above the baseline: -rect.bottom = 4)
//   glyphWidth   = 24   (0.5 em ink box: rect.right - rect.left)
//   glyphAdvance = 24   (getTextWidths of a 0.5 em symbol glyph)
//   glyphOffX    =  0   (Paint.Align.LEFT, so rect.left = 0)
//   -> ink rect = (left 0, top -39, right 24, bottom -4)
//   -> 35 <= height + leading (54) and <= ascent - descent (30): the ink fits.
//
// Bitmap box, from loadBitmapDynamic's own arithmetic with f=0, f2=0, f3=0 and
// outline mode OUTLINE_NONE (i2=0, so f4 = 1.0):
//   fFloor  = floor((0 + 0) - 1.0)          = -1   -> bmpLeft   = -1
//   fCeil   = ceil (24 + 0 + 1.0)            = 25
//   fFloor2 = floor((-39 + 0) - 1.0)         = -40  -> bmpTop    = 40
//   fCeil2  = ceil ((-4 + 0) + 1.0)          = -3
//   bmpWidth  = 25 - (-1)  = 26   (ink 24 px + 1 px outline each side)
//   bmpHeight = -3 - (-40) = 37   (ink 35 px + 1 px outline top and bottom)
//   bmpPitch  = getRowBytes() = 26, because ALPHA_8 is one byte per pixel
//   bmpData   = new byte[26 * 37] = 962 bytes
//   -> ink occupies bitmap columns 1..24 of 0..25 and rows 1..36 of 0..36, so
//      the whole ink box is inside the bitmap it claims to describe.
//
// These are the OUTLINE_NONE, zero-offset numbers. loadBitmap/loadBitmapDynamic
// take (codePoint, offsetX, offsetY, stroke, outline) and the offset/stroke
// arguments are deliberately NOT read back out of the AArch64 va_list (a
// variadic float is only readable via va_arg(ap, double) and the guest's
// native signature is not in evidence), so the outline modes 1 and 3 will not
// be reflected in what the guest gets back. Documented, not silent.
constexpr int32_t kFontSizeX100 = 4800;  // 48.00 px, getSize()
constexpr float kFontAscent = 39.0f;
constexpr float kFontDescent = 9.0f;
constexpr float kFontHeight = 48.0f;
constexpr float kFontTop = 40.0f;
constexpr float kFontBottom = 11.0f;
constexpr float kFontLeading = 6.0f;
constexpr float kFontGlyphOffX = 0.0f;
constexpr float kFontGlyphOffY = 39.0f;
constexpr float kFontGlyphWidth = 24.0f;
constexpr float kFontGlyphHeight = 35.0f;
constexpr float kFontGlyphAdvance = 24.0f;
constexpr int32_t kFontBmpLeft = -1;
constexpr int32_t kFontBmpTop = 40;
constexpr int32_t kFontBmpWidth = 26;
constexpr int32_t kFontBmpHeight = 37;
constexpr int32_t kFontBmpPitch = 26;
constexpr int32_t kFontBmpBytes = kFontBmpWidth * kFontBmpHeight;  // 962

struct FakeFont {
    uint32_t magic;        // 'FNTO'
    uint32_t initialised;  // 1 once init() has answered true
    uintptr_t bmpData;     // FakeByteArray handle, 0 before the first loadBitmap
    // The real Font.init arguments. The Java class's getSize(),
    // getTypeface() and getWidthScale() read exactly these, and
    // GlyphVector.initWithParagraph() asks the Font for them, so they have
    // to survive the call that set them.
    float size;
    float widthScale;
    uint32_t bold;
    uint32_t italic;
    char path[96];
    // The REAL metrics of the face the guest named, at the size it asked
    // for.  Font.init() reads Paint.getFontMetrics() of that face, and the
    // guest's own layout reads these six numbers back, so they have to be
    // measured rather than assumed.  measured == 0 keeps the synthetic
    // fallback (a face that could not be opened).
    float ascent;
    float descent;
    float height;
    float top;
    float bottom;
    float leading;
    uint32_t measured;
    // Per-glyph metrics captured by Font.loadGlyph(int codePoint)
    float glyphOffX;
    float glyphOffY;
    float glyphWidth;
    float glyphHeight;
    float glyphAdvance;
    uint32_t hasGlyphMetrics;
    // Per-glyph bitmap geometry captured by Font.loadBitmap / loadBitmapDynamic
    int32_t bmpLeft;
    int32_t bmpTop;
    int32_t bmpWidth;
    int32_t bmpHeight;
    int32_t bmpPitch;
    uint32_t hasBmpMetrics;
};

constexpr uint32_t kFakeFontMagic = 0x4F544E46;  // FNTO

// The guest creates one Font per (face, style, size) and hands the SAME Font
// to every GlyphVector that uses it: archive 20261024-010947-eden-shot2 shows
// 149 FindClass("com/firemint/realracing/Font") calls and 149 Font.init
// calls in one run. One global Font therefore sized every paragraph from
// whichever Font happened to be created last, so the Font objects get a
// table of their own.
//
// It is deliberately NOT the fake-object pool: the guest holds a Font for the
// whole run and hands it back on every initWithParagraph, while the pool
// recycles a slot every 512 objects.
constexpr size_t kMaxFakeFonts = 512;
Mutex g_fakeFontMutex{};
FakeFont g_fakeFonts[kMaxFakeFonts]{};
std::atomic<size_t> g_fakeFontCount{0};

FakeFont* allocateFakeFont() {
    mutexLock(&g_fakeFontMutex);
    size_t index = g_fakeFontCount.load(std::memory_order_relaxed);
    if (index >= kMaxFakeFonts) {
        // The table is full. Reuse the first slot rather than refusing: a
        // stale Font costs the wrong text size, not a crash.
        index = 0;
    } else {
        g_fakeFontCount.store(index + 1, std::memory_order_release);
    }
    FakeFont& font = g_fakeFonts[index];
    font.magic = kFakeFontMagic;
    font.initialised = 0;
    font.bmpData = 0;
    font.size = kFontSizeX100 / 100.0f;
    font.widthScale = 1.0f;
    font.bold = 0;
    font.italic = 0;
    font.ascent = kFontAscent;
    font.descent = kFontDescent;
    font.height = kFontHeight;
    font.top = kFontTop;
    font.bottom = kFontBottom;
    font.leading = kFontLeading;
    font.measured = 0;
    font.glyphOffX = kFontGlyphOffX;
    font.glyphOffY = kFontGlyphOffY;
    font.glyphWidth = kFontGlyphWidth;
    font.glyphHeight = kFontGlyphHeight;
    font.glyphAdvance = kFontGlyphAdvance;
    font.hasGlyphMetrics = 0;
    font.bmpLeft = kFontBmpLeft;
    font.bmpTop = kFontBmpTop;
    font.bmpWidth = kFontBmpWidth;
    font.bmpHeight = kFontBmpHeight;
    font.bmpPitch = kFontBmpPitch;
    font.hasBmpMetrics = 0;
    font.path[0] = '\0';
    mutexUnlock(&g_fakeFontMutex);
    return &font;
}

FakeFont* asFontObject(uintptr_t handle) {
    if (handle == 0) {
        return nullptr;
    }
    const size_t count = g_fakeFontCount.load(std::memory_order_acquire);
    const size_t limit = count < kMaxFakeFonts ? count : kMaxFakeFonts;
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_fakeFonts[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_fakeFonts[limit]);
    if (handle < start || handle >= end ||
        (handle - start) % sizeof(FakeFont) != 0) {
        return nullptr;
    }
    FakeFont* font = reinterpret_cast<FakeFont*>(handle);
    return font->magic == kFakeFontMagic ? font : nullptr;
}

// The Font parameters GlyphVector needs. See glyph_vector.cpp.
void fontRequestFor(uintptr_t fontHandle, float* sizePx, float* widthScale,
                    bool* bold, char* path, size_t pathCapacity) {
    if (sizePx != nullptr) *sizePx = kFontSizeX100 / 100.0f;
    if (widthScale != nullptr) *widthScale = 1.0f;
    if (bold != nullptr) *bold = false;
    if (path != nullptr && pathCapacity > 0) path[0] = '\0';
    FakeFont* font = asFontObject(fontHandle);
    if (font == nullptr) {
        return;
    }
    if (sizePx != nullptr) *sizePx = font->size;
    if (widthScale != nullptr) *widthScale = font->widthScale;
    if (bold != nullptr) *bold = font->bold != 0;
    if (path != nullptr && pathCapacity > 0) {
        rawCopy(path, pathCapacity, font->path);
    }
}

// The byte[] behind bmpData. Allocated through the existing NewByteArray slot
// so the guest gets a real array record - magic, length, readable data pointer -
// rather than the 1-byte char sentinel. Every glyph the guest asks for has the
// same box (see the arithmetic above), so the array is allocated once and
// reused; that also keeps NewByteArray's own boot line off the retry path.
// asByteArray revalidates the record, so a pool recycle by the PNG staging path
// is detected and the array re-made rather than handed back as a dangling
// handle.
uintptr_t fontBmpDataForSize(FakeFont* font, int32_t neededBytes) {
    if (font == nullptr) {
        return 0;
    }
    if (neededBytes <= 0) {
        neededBytes = kFontBmpBytes;
    }
    if (font->bmpData != 0) {
        mutexLock(&g_byteArrayMutex);
        FakeByteArray* existing = asByteArrayLocked(font->bmpData);
        if (existing != nullptr && existing->capacity >= neededBytes) {
            existing->length = neededBytes;
            mutexUnlock(&g_byteArrayMutex);
            return font->bmpData;
        }
        mutexUnlock(&g_byteArrayMutex);
        pinByteArray(font->bmpData, false);
        releaseByteArray(font->bmpData, false);
        font->bmpData = 0;
    }
    // Allocate with generous initial capacity so subsequent glyphs of varying
    // sizes reuse the same FakeByteArray slot without churning the pool.
    const int32_t allocSize = neededBytes < 8192 ? 8192 : neededBytes;
    font->bmpData = jniNewByteArray(0, allocSize);
    if (font->bmpData != 0) {
        pinByteArray(font->bmpData, true);
        mutexLock(&g_byteArrayMutex);
        FakeByteArray* created = asByteArrayLocked(font->bmpData);
        if (created != nullptr) {
            created->length = neededBytes;
        }
        mutexUnlock(&g_byteArrayMutex);
    }
    return font->bmpData;
}

uintptr_t fontBmpData(FakeFont* font) {
    if (font == nullptr) {
        return 0;
    }
    const int32_t needed =
        font->hasBmpMetrics != 0 && font->bmpWidth > 0 && font->bmpHeight > 0
            ? font->bmpWidth * font->bmpHeight
            : kFontBmpBytes;
    return fontBmpDataForSize(font, needed);
}

// Which of the Font's fields the guest actually reads.
//
// The port can only make a field right if the guest reads it, so this says
// which ones it reads, once each.  Without it, a field that the guest never
// touches and a field that drives the whole layout look the same: both are
// answered, and both are plausible.
void fontNoteFieldRead(const char* name) {
    if (name == nullptr) {
        return;
    }
    static char seen[24][32];
    static size_t seenCount = 0;
    for (size_t i = 0; i < seenCount; ++i) {
        if (rawEquals(seen[i], name)) {
            return;
        }
    }
    if (seenCount >= 24) {
        return;
    }
    rawCopy(seen[seenCount], sizeof(seen[seenCount]), name);
    ++seenCount;
    char details[64];
    __builtin_snprintf(details, sizeof(details), "field=%s", name);
    guestViewWideLog("jni-font-field", 0, 0, details);
}

float fontFloatField(const FakeFont* font, const char* name) {
    if (font == nullptr || name == nullptr) {
        return 0.f;
    }
    fontNoteFieldRead(name);
    // The real face at the real size when it could be measured; the synthetic
    // 48 px set otherwise.  Both are in the game's signs: ascent, descent,
    // top, bottom and leading positive, height == ascent + descent.
    const bool real = font->measured != 0;
    if (rawEquals(name, "ascent")) return real ? font->ascent : kFontAscent;
    if (rawEquals(name, "descent")) return real ? font->descent : kFontDescent;
    if (rawEquals(name, "height")) return real ? font->height : kFontHeight;
    if (rawEquals(name, "top")) return real ? font->top : kFontTop;
    if (rawEquals(name, "bottom")) return real ? font->bottom : kFontBottom;
    if (rawEquals(name, "leading")) return real ? font->leading : kFontLeading;
    const bool realGlyph = font->hasGlyphMetrics != 0;
    if (rawEquals(name, "glyphOffX")) return realGlyph ? font->glyphOffX : kFontGlyphOffX;
    if (rawEquals(name, "glyphOffY")) return realGlyph ? font->glyphOffY : kFontGlyphOffY;
    if (rawEquals(name, "glyphWidth")) return realGlyph ? font->glyphWidth : kFontGlyphWidth;
    if (rawEquals(name, "glyphHeight")) return realGlyph ? font->glyphHeight : kFontGlyphHeight;
    if (rawEquals(name, "glyphAdvance")) return realGlyph ? font->glyphAdvance : kFontGlyphAdvance;
    return 0.f;
}

int32_t fontIntField(const FakeFont* font, const char* name) {
    if (font == nullptr || name == nullptr) {
        return 0;
    }
    fontNoteFieldRead(name);
    const bool realBmp = font->hasBmpMetrics != 0;
    if (rawEquals(name, "bmpLeft")) return realBmp ? font->bmpLeft : kFontBmpLeft;
    if (rawEquals(name, "bmpTop")) return realBmp ? font->bmpTop : kFontBmpTop;
    if (rawEquals(name, "bmpWidth")) return realBmp ? font->bmpWidth : kFontBmpWidth;
    if (rawEquals(name, "bmpHeight")) return realBmp ? font->bmpHeight : kFontBmpHeight;
    if (rawEquals(name, "bmpPitch")) return realBmp ? font->bmpPitch : kFontBmpPitch;
    return 0;
}

bool fontBoolMethod(const char* name) {
    return rawEquals(name, "init") || rawEquals(name, "loadGlyph") ||
           rawEquals(name, "loadBitmap") || rawEquals(name, "loadBitmapDynamic");
}

// One line per Font lifecycle step, the first time it happens only, so a run
// shows the sequence without putting anything on the per-frame retry path.
bool g_fontLoggedInit = false;
bool g_fontLoggedGlyph = false;
bool g_fontLoggedBitmap = false;
bool g_fontLoggedSummary = false;

// The real size and style of every Font the guest asks for. The synthetic
// 48 px was all the port had before, and it is the number the paragraph text
// would have been laid out with, so it has to be visible when it is wrong.
void fontNoteInit(const FakeFont* font) {
    static unsigned s_initLines = 0;
    if (s_initLines >= 32) {
        return;
    }
    ++s_initLines;
    g_fontLoggedInit = true;
    char details[224];
    __builtin_snprintf(details, sizeof(details),
                       "init -> true size=%.2f widthScale=%.2f bold=%u "
                       "italic=%u path=%s (was synthetic %.2f px)",
                       font != nullptr ? font->size : 0.f,
                       font != nullptr ? font->widthScale : 0.f,
                       font != nullptr ? font->bold : 0u,
                       font != nullptr ? font->italic : 0u,
                       (font != nullptr && font->path[0] != '\0') ? font->path
                                                                : "(none)",
                       kFontSizeX100 / 100.0);
    rawLog("[jni] Font ");
    rawLog(details);
    rawLog("\n");
}

void fontNoteGlyph(const FakeFont* font) {
    if (g_fontLoggedGlyph) {
        return;
    }
    g_fontLoggedGlyph = true;
    const bool realGlyph = font != nullptr && font->hasGlyphMetrics != 0;
    char details[192];
    __builtin_snprintf(details, sizeof(details),
                       "loadGlyph -> true offX=%.1f offY=%.1f width=%.1f "
                       "height=%.1f advance=%.1f real=%d",
                       realGlyph ? font->glyphOffX : kFontGlyphOffX,
                       realGlyph ? font->glyphOffY : kFontGlyphOffY,
                       realGlyph ? font->glyphWidth : kFontGlyphWidth,
                       realGlyph ? font->glyphHeight : kFontGlyphHeight,
                       realGlyph ? font->glyphAdvance : kFontGlyphAdvance,
                       realGlyph ? 1 : 0);
    rawLog("[jni] Font ");
    rawLog(details);
    rawLog("\n");
}

// The end-of-setup line: every value this object hands the guest, so a run can
// be diffed against the arithmetic in the comment above. Once, via the
// no-fsync guest-view log.
//
// The six metrics are the REAL ones (the face the guest named, at the size it
// asked for) when the face could be opened, and the synthetic 48 px set when
// it could not.  "measured=1" says which one this line is.
void fontNoteSummary(const FakeFont* font, uintptr_t bmpData) {
    if (g_fontLoggedSummary) {
        return;
    }
    g_fontLoggedSummary = true;
    int32_t bytes = 0;
    const uint8_t* probe = byteArrayBytes(bmpData, &bytes);
    const bool real = font != nullptr && font->measured != 0;
    const bool realGlyph = font != nullptr && font->hasGlyphMetrics != 0;
    const bool realBmp = font != nullptr && font->hasBmpMetrics != 0;
    const float size = font != nullptr ? font->size : kFontSizeX100 / 100.0f;
    const float ascent = real ? font->ascent : kFontAscent;
    const float descent = real ? font->descent : kFontDescent;
    const float height = real ? font->height : kFontHeight;
    const float top = real ? font->top : kFontTop;
    const float bottom = real ? font->bottom : kFontBottom;
    const float leading = real ? font->leading : kFontLeading;
    char details[384];
    __builtin_snprintf(
        details, sizeof(details),
        "measured=%d size=%.2f ascent=%.0f descent=%.0f height=%.0f "
        "top=%.0f bottom=%.0f leading=%.0f glyphOffX=%.0f glyphOffY=%.0f "
        "glyphWidth=%.0f glyphHeight=%.0f glyphAdvance=%.0f bmpLeft=%d "
        "bmpTop=%d bmpWidth=%d bmpHeight=%d bmpPitch=%d bmpDataBytes=%d "
        "bmpDataReadable=%d",
        real ? 1 : 0, size, ascent, descent, height, top, bottom, leading,
        realGlyph ? font->glyphOffX : kFontGlyphOffX,
        realGlyph ? font->glyphOffY : kFontGlyphOffY,
        realGlyph ? font->glyphWidth : kFontGlyphWidth,
        realGlyph ? font->glyphHeight : kFontGlyphHeight,
        realGlyph ? font->glyphAdvance : kFontGlyphAdvance,
        realBmp ? font->bmpLeft : kFontBmpLeft,
        realBmp ? font->bmpTop : kFontBmpTop,
        realBmp ? font->bmpWidth : kFontBmpWidth,
        realBmp ? font->bmpHeight : kFontBmpHeight,
        realBmp ? font->bmpPitch : kFontBmpPitch, bytes,
        probe != nullptr ? 1 : 0);
    guestViewWideLog("jni-font-metrics", static_cast<unsigned long long>(bytes),
                     0, details);
}

// A value whose length is known.
bool rawEqualsN(const char* left, const char* right, size_t length) {
    if (left == nullptr || right == nullptr) {
        return false;
    }
    for (size_t index = 0; index < length; ++index) {
        if (left[index] != right[index]) {
            return false;
        }
        if (left[index] == '\0') {
            return true;
        }
    }
    // The stored value must not be longer than the new one, or "ab" and "abc"
    // would be the same string.
    return left[length] == '\0';
}

void rawCopyN(char* destination, size_t capacity, const char* source, size_t length) {
    if (destination == nullptr || capacity == 0) {
        return;
    }
    size_t index = 0;
    while (index < length && index + 1 < capacity) {
        destination[index] = source[index];
        ++index;
    }
    destination[index] = '\0';
}

size_t rawStrlenBounded(const char* text, size_t maxLen) {
    if (text == nullptr) {
        return 0;
    }
    size_t len = 0;
    while (len < maxLen && text[len] != '\0') {
        ++len;
    }
    return len;
}

uint64_t hashBytesFnv1a(const char* data, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h == 0 ? 1ULL : h;
}

void jniStringHashInsertLocked(size_t slotIndex, uint64_t hash) {
    size_t bucket = static_cast<size_t>(hash & (kJniStringHashSlots - 1));
    for (size_t probe = 0; probe < kJniStringHashSlots; ++probe) {
        const int16_t e = g_jniStringHash[bucket];
        if (e <= 0) {
            if (e < 0 && g_jniStringTombstones > 0) {
                --g_jniStringTombstones;
            }
            g_jniStringHash[bucket] = static_cast<int16_t>(slotIndex + 1);
            return;
        }
        bucket = (bucket + 1) & (kJniStringHashSlots - 1);
    }
}

void jniStringHashRemoveLocked(size_t slotIndex, uint64_t hash) {
    const int16_t target = static_cast<int16_t>(slotIndex + 1);
    size_t bucket = static_cast<size_t>(hash & (kJniStringHashSlots - 1));
    for (size_t probe = 0; probe < kJniStringHashSlots; ++probe) {
        const int16_t e = g_jniStringHash[bucket];
        if (e == 0) {
            return;
        }
        if (e == target) {
            g_jniStringHash[bucket] = -1;
            ++g_jniStringTombstones;
            return;
        }
        bucket = (bucket + 1) & (kJniStringHashSlots - 1);
    }
}

void jniStringHashRebuildLocked() {
    __builtin_memset(g_jniStringHash, 0, sizeof(g_jniStringHash));
    g_jniStringTombstones = 0;
    for (size_t i = 0; i < g_jniStringCount; ++i) {
        if (g_jniStrings[i].magic == kJniStringMagic) {
            jniStringHashInsertLocked(i, g_jniStringHashes[i]);
        }
    }
}

uintptr_t makeJniStringN(const char* value, size_t length) {
    if (value == nullptr) {
        value = "";
        length = 0;
    }
    if (length >= sizeof(g_jniStrings[0].value)) {
        length = sizeof(g_jniStrings[0].value) - 1;
    }
    if (length == 0) {
        return reinterpret_cast<uintptr_t>(&g_fakeStringObject);
    }
    const uint64_t hash = hashBytesFnv1a(value, length);

    mutexLock(&g_jniStringMutex);
    size_t bucket = static_cast<size_t>(hash & (kJniStringHashSlots - 1));
    for (size_t probe = 0; probe < kJniStringHashSlots; ++probe) {
        const int16_t e = g_jniStringHash[bucket];
        if (e == 0) {
            break;
        }
        if (e > 0) {
            const size_t idx = static_cast<size_t>(e - 1);
            if (g_jniStringHashes[idx] == hash &&
                g_jniStringLens[idx] == length &&
                g_jniStrings[idx].magic == kJniStringMagic &&
                rawEqualsN(g_jniStrings[idx].value, value, length)) {
                const uintptr_t handle = reinterpret_cast<uintptr_t>(&g_jniStrings[idx]);
                mutexUnlock(&g_jniStringMutex);
                return handle;
            }
        }
        bucket = (bucket + 1) & (kJniStringHashSlots - 1);
    }

    size_t index = 0;
    if (g_jniStringCount < kMaxJniStrings) {
        index = g_jniStringCount++;
    } else {
        index = g_jniStringCursor;
        g_jniStringCursor = (g_jniStringCursor + 1) % kMaxJniStrings;
        jniStringHashRemoveLocked(index, g_jniStringHashes[index]);
        if (g_jniStringTombstones >= 1024) {
            jniStringHashRebuildLocked();
        }
    }
    g_jniStrings[index].magic = kJniStringMagic;
    rawCopyN(g_jniStrings[index].value, sizeof(g_jniStrings[index].value), value,
             length);
    g_jniStringHashes[index] = hash;
    g_jniStringLens[index] = static_cast<uint16_t>(length);
    jniStringHashInsertLocked(index, hash);
    const uintptr_t handle = reinterpret_cast<uintptr_t>(&g_jniStrings[index]);
    mutexUnlock(&g_jniStringMutex);
    return handle;
}

uintptr_t makeJniString(const char* value) {
    if (value == nullptr) {
        value = "";
    }
    if (value[0] == '\0') {
        return reinterpret_cast<uintptr_t>(&g_fakeStringObject);
    }
    const size_t length = rawStrlenBounded(value, sizeof(g_jniStrings[0].value) - 1);
    return makeJniStringN(value, length);
}

const char* jniStringValue(uintptr_t string) {
    if (string == reinterpret_cast<uintptr_t>(&g_fakeStringObject)) {
        return g_fakeStringObject.value;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_jniStrings[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_jniStrings[kMaxJniStrings]);
    if (string >= start && string < end &&
        (string - start) % sizeof(JniStringHandle) == 0) {
        const JniStringHandle* handle = reinterpret_cast<const JniStringHandle*>(string);
        if (handle->magic == kJniStringMagic) {
            return handle->value;
        }
    }
    return g_emptyUtfString;
}

// ---- distinct, stable named objects (getComponent / loadClass) -----------
//
// getComponent("...") and loadClass("...") both name what they want, and the
// reference port answers loadClass with a *different* Class per class name
// (lang_ClassLoader.cpp:33-35, a pointer into its own class registry). The
// shared g_fakeObjectObject made every one of those requests return the same
// handle, so any guest-side identity test collapsed.
//
// Identity therefore has to be stable, not merely distinct: the guest stores
// these handles and hands them back on later calls, so a request that returned
// a fresh address each time would be strictly worse than the old constant.
// Keyed on the call's method plus what it asked for, so the same request
// always yields the same object and two different requests never alias.
//
// Layout is deliberately opaque (magic + key). Every JNI slot in this file
// dispatches on methodId and never dereferences a jobject, so no field can be
// read back; the key is carried for logging, not for the guest.
struct FakeNamedObject {
    uint32_t magic; // 'CMPO'
    char key[80];
};

constexpr uint32_t kNamedObjectMagic = 0x4F504D43; // CMPO
constexpr size_t kMaxNamedObjects = 64;
Mutex g_namedObjectMutex{};
FakeNamedObject g_namedObjects[kMaxNamedObjects]{};
std::atomic<size_t> g_namedObjectCount{0};

bool isNamedObject(uintptr_t handle) {
    const size_t count = g_namedObjectCount.load(std::memory_order_acquire);
    const uintptr_t start = reinterpret_cast<uintptr_t>(&g_namedObjects[0]);
    const uintptr_t end = reinterpret_cast<uintptr_t>(&g_namedObjects[count]);
    return handle >= start && handle < end &&
           ((handle - start) % sizeof(FakeNamedObject)) == 0;
}

const char* namedObjectKey(uintptr_t handle) {
    if (!isNamedObject(handle)) {
        return nullptr;
    }
    const FakeNamedObject* obj = reinterpret_cast<const FakeNamedObject*>(handle);
    return obj->magic == kNamedObjectMagic ? obj->key : nullptr;
}

uintptr_t namedObjectFor(const char* key) {
    if (key == nullptr || key[0] == '\0') {
        registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeObjectObject),
                           "namedObjectFor/empty-sentinel");
        return reinterpret_cast<uintptr_t>(&g_fakeObjectObject);
    }
    uintptr_t created = 0;
    bool full = false;
    mutexLock(&g_namedObjectMutex);
    const size_t count = g_namedObjectCount.load(std::memory_order_relaxed);
    for (size_t index = 0; index < count; ++index) {
        if (g_namedObjects[index].magic == kNamedObjectMagic &&
            rawEquals(g_namedObjects[index].key, key)) {
            const uintptr_t found = reinterpret_cast<uintptr_t>(&g_namedObjects[index]);
            mutexUnlock(&g_namedObjectMutex);
            return found;
        }
    }
    if (count >= kMaxNamedObjects) {
        full = true;
    } else {
        FakeNamedObject& object = g_namedObjects[count];
        rawCopy(object.key, sizeof(object.key), key);
        object.magic = kNamedObjectMagic;
        g_namedObjectCount.store(count + 1, std::memory_order_release);
        created = reinterpret_cast<uintptr_t>(&object);
    }
    mutexUnlock(&g_namedObjectMutex);
    if (full) {
        registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeObjectObject),
                           "namedObjectFor/table-full-sentinel");
        return reinterpret_cast<uintptr_t>(&g_fakeObjectObject);
    }
    registerHostHandle(created, "namedObjectFor/new");
    return created;
}

// First variadic JNI argument, read only when it is one of our own string
// handles.
//
// AArch64 va_list is a struct, so `args` is a pointer to the caller's va_list
// and raw `*args` dereference would read gp_offset, not the argument - the
// same va_list* / va_arg(*vap, ...) shape loadTextureFromMemoryArgs uses.
// jniStringValue matches against known handles and returns "" for anything
// else, so a foreign pointer is never dereferenced; the caller gets nullptr
// and the shared sentinel answer.
const char* firstStringArg(void* args, uintptr_t* outHandle) {
    if (outHandle != nullptr) {
        *outHandle = 0;
    }
    if (args == nullptr) {
        return nullptr;
    }
    va_list* vap = reinterpret_cast<va_list*>(args);
    const uintptr_t handle = reinterpret_cast<uintptr_t>(va_arg(*vap, void*));
    if (outHandle != nullptr) {
        *outHandle = handle;
    }
    if (handle == 0) {
        return nullptr;
    }
    const char* value = jniStringValue(handle);
    return (value != nullptr && value[0] != '\0') ? value : nullptr;
}

// getComponent(...) and loadClass(String) get a distinct object per requested
// name. Returns 0 when the method is not one of those, so the caller keeps its
// existing per-method behaviour. outArg carries the raw first argument so the
// log can show what the guest actually passed.
//
// loadClass takes a String, and the requested class name resolves cleanly.
// getComponent does NOT: the argument observed on device is 0x0 / 0x10 / 0x63
// and two host-range values, i.e. an id or handle rather than a jstring. So the
// key is the resolved name when there is one and the raw argument otherwise.
// Keying on the raw value is what makes identity a faithful function of the
// request without having to guess getComponent's real signature; its one
// limitation is that two components that pass the same argument share an
// object, which is the same thing the old constant did but no worse.
uintptr_t jniNamedObjectForMethod(uintptr_t methodId, void* args,
                                  uintptr_t* outArg) {
    const char* name = jniMethodName(methodId);
    if (name == nullptr) {
        return 0;
    }
    if (!rawEquals(name, "getComponent") && !rawEquals(name, "GetComponent") &&
        !rawEquals(name, "loadClass")) {
        return 0;
    }
    uintptr_t handle = 0;
    const char* text = firstStringArg(args, &handle);
    if (outArg != nullptr) {
        *outArg = handle;
    }
    // Method name in the key so a loadClass and a getComponent that happen to
    // pass the same argument never alias each other's object.
    char key[96];
    if (text != nullptr) {
        __builtin_snprintf(key, sizeof(key), "%.40s:%.40s", name, text);
    }
    else {
        __builtin_snprintf(key, sizeof(key), "%s:arg:%llx", name,
                           (unsigned long long)handle);
    }
    return namedObjectFor(key);
}

// Switch for the per-call entry/exit pair added 2026-10-05 on three bridge
// sites. Each marker is a file write on a path the guest hits in a loop, so it
// is the one piece of this session's instrumentation that can plausibly cost
// the guest measurable time -- and the PC sampler then spends its samples
// inside this port's own name lookup instead of in the guest. Default OFF,
// because the pair did not exist before tonight and the pre-investigation
// behaviour is the correct default. Turn it on when a run needs the names.
#ifndef RR3_JNI_PAIR_LOG
#define RR3_JNI_PAIR_LOG 0
#endif

// A/B switch for the shared dummy handle. 0 = one object for every call (the
// shipped behaviour), 1 = a distinct object per call. See fakeObjectHandle().
#ifndef RR3_FRESH_FAKE_OBJECT
#define RR3_FRESH_FAKE_OBJECT 0
#endif

// The handle handed back for a method that must yield an object but whose real
// result this port does not model.
//
// WHY THIS IS BEING A/B'D. The guest's container destructor at 0xcd2abc walks a
// node chain with `cursor -= 0x30` and deletes each node, exiting only when the
// cursor equals the sentinel it started from. In a 10-minute run the PC sampler
// put it at 0xcd2abc five times and at 0xcd2ad0 three times, and those were the
// only two distinct guest addresses in the whole run: **that loop is the spin**.
//
// This port returns ONE `char g_fakeObjectObject{}` for getComponent,
// getCustomProperties, keySet, iterator and put. In the same run getComponent
// alone was called 16 times and every call returned the same address. A single
// handle inserted into a container once per call is a self-referential node, and
// a walk that never meets its end pointer never terminates.
//
// The comment this replaces argued that "the shared sentinel is the right answer
// (one object, not a per-call fresh one)". That argument is now the prime
// suspect, so it gets tested rather than defended. The default stays 0 until a
// run shows which shape the guest survives.
uintptr_t fakeObjectHandle(const char* name) {
    (void)name;
#if RR3_FRESH_FAKE_OBJECT
    // 0x40 of stride, NOT 1: two pool entries must never sit exactly 0x30
    // apart, or the A/B would manufacture a chain that looks valid.
    struct Slot { char pad[0x40]; };
    static Slot pool[256];
    static std::atomic<unsigned> next{0};
    const unsigned i = next.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<uintptr_t>(&pool[i % 256]);
#else
    // The shared service object: ONE object, but with real storage.
    //
    // This is the shape the predecessor port had, and the shape the guest is
    // written against. Two earlier shapes were tried and both are wrong:
    //
    //   * the one-byte &g_fakeObjectObject (what this used to be): the guest
    //     cannot tell the services apart -- which it depends on -- but any
    //     facade that writes instance fields corrupts the host, because the
    //     object is one byte wide. The dispatch interlock has been refusing
    //     exactly that write ever since.
    //   * one object per service (archive 20261019-164120-keyed1): storage
    //     solved, and the guest died at frame 4, because it relies on getting
    //     the same address back.
    //
    // The third shape satisfies both: one address, allocated. The predecessor
    // got this for free from jni/jni.cpp's NewObjectV, which allocates; this
    // port's jni_bridge.cpp does not, and the difference is the whole gap.
    //
    // Allocated once and reused, so identity is stable, and through
    // newFakeObject so the dispatch interlock recognises it as ours.
    static uintptr_t shared = 0;
    if (::rr3::gfxObjectIdentity()) {
        if (shared == 0) {
            shared = newFakeObject(0);
            pinFakeObject(shared);
        }
        return shared;
    }
    // objid=0 restores the one-byte sentinel exactly.
    return reinterpret_cast<uintptr_t>(&g_fakeObjectObject);
#endif
}

const char* platformStringForMethod(const char* name) {
    if (name == nullptr) {
        return "";
    }
    if (rawEquals(name, "getDeviceUID")) return "switch-rr3-native";
    if (rawEquals(name, "GetDeviceUID")) return "switch-rr3-native";
    if (rawEquals(name, "getModelID")) return "Nintendo Switch";
    if (rawEquals(name, "getModelName")) return "Nintendo Switch";
    if (rawEquals(name, "GetDeviceModel")) return "Nintendo Switch";
    if (rawEquals(name, "GetDeviceHardware")) return "Nintendo Switch";
    if (rawEquals(name, "getBuildDevice")) return "nx";
    if (rawEquals(name, "getBuildManufacturer")) return "Nintendo";
    if (rawEquals(name, "getScreenDensityName")) return "mdpi";
    // Platform.getScreenSizeName() maps Configuration.screenLayout size bits
    // to small/normal/large/xlarge. Switch (1280x720) is Android "large".
    if (rawEquals(name, "getScreenSizeName")) return "large";
    if (rawEquals(name, "getSupportedAbis")) return "arm64-v8a";
    if (rawEquals(name, "getCpuName")) return "ARM Cortex-A57";
    if (rawEquals(name, "getPackageName")) return "com.ea.games.r3_row";
    if (rawEquals(name, "GetPackageName")) return "com.ea.games.r3_row";
    if (rawEquals(name, "getAppName")) return "Real Racing 3";
    if (rawEquals(name, "getAppVersion")) return "14.0.1";
    if (rawEquals(name, "GetBuildVersion")) return "14.0.1";
    if (rawEquals(name, "GetDeviceFirmwareVersion")) return "Horizon";
    if (rawEquals(name, "GetDeviceMacAddress")) return "02:00:00:00:00:00";
    if (rawEquals(name, "GetAdvertisingID")) return "";
    // Amazon-only advertising id; offline Switch build has none.
    if (rawEquals(name, "getAmazonAdvertisingId")) return "";
    if (rawEquals(name, "GetLocalIp")) return "0.0.0.0";
    if (rawEquals(name, "getAppPath")) return "sdmc:/switch/rr3-native-rehost";
    if (rawEquals(name, "getOsVersion")) return "Horizon";
    // getExternalStorageState is an int method (mounted閳?) 閳?see
    // platformIntForMethod; do not answer it from the string path.
    if (rawEquals(name, "getExternalStorageDir")) return "sdmc:/switch/rr3-native-rehost";
    if (rawEquals(name, "getLocale")) {
        switch (platform::effectiveOverlayLanguage(switchPlatformSettings())) {
            case platform::OverlayLanguage::ZhHant: return "zh_TW";
            case platform::OverlayLanguage::En:     return "en_US";
            case platform::OverlayLanguage::Ja:     return "ja_JP";
            case platform::OverlayLanguage::ZhHans:
            default:                                return "zh_CN";
        }
    }
    if (rawEquals(name, "getCountry")) {
        switch (platform::effectiveOverlayLanguage(switchPlatformSettings())) {
            case platform::OverlayLanguage::ZhHant: return "TW";
            case platform::OverlayLanguage::En:     return "US";
            case platform::OverlayLanguage::Ja:     return "JP";
            case platform::OverlayLanguage::ZhHans:
            default:                                return "CN";
        }
    }
    if (rawEquals(name, "getMobileDataType")) return "";
    if (rawEquals(name, "GetWifiSSID")) return "";
    if (rawEquals(name, "getCarrier")) return "";
    if (rawEquals(name, "getCarrierName")) return "";
    if (rawEquals(name, "getCloudcellEnvironment")) return "switch";
    if (rawEquals(name, "getStarlightEnvironment")) return "switch";
    // A/B 2026-10-04, RESULT NULL. Archive 20261004-181329-remotecfg against
    // 20261004-175843-opensize: every counter identical.
    //
    //                        baseline   "{}" returned
    //   Corrupted JSON config      1              1
    //   startMusic disabled       2              2
    //   LoadReadOnlyMappedFile    6              6
    //   stat ENOENT            1133           1133
    //   mmap ok                 124            124
    //
    // The hypothesis was that this getter feeds the guest's JSON config, because
    // the csdk.* keys it looks up ARE remote-config keys. It is not: the method
    // is either never called on this path or its result is discarded. Back to
    // "", which is the pre-investigation behaviour.
    //
    // What survives from this: the guest's config schema is fully recovered
    // (93 csdk.* keys, from a csdk\.[A-Za-z0-9_.]+ scan of the image, including
    // a complete disabled.* family that is the honest offline answer), and the
    // failure is definitely NOT an empty file and NOT a JNI string we control.
    // Finding the actual source needs the guest's PC, which Eden will not give.
    if (rawEquals(name, "GetStringValueFromRemoteConfig")) return "";
    // Offline: no EA Tracking/Synergy component. Returning a non-null fake
    // made Java call methods on a sentinel and stall cloudcell init.
    if (rawEquals(name, "getComponent")) return nullptr;
    // GetEADeviceId / getEADeviceId, 2026-10-21 (rewritten 2026-10-21, second
    // pass -- the first answer never reached the guest at all).
    //
    // WHAT THE FIRST ANSWER GOT WRONG
    // --------------------------------
    // The first answer matched the name "GetEADeviceId". The guest's JNI method
    // name is "getEADeviceId" -- lower-case g -- and rawEquals() above is
    // byte-exact and case-SENSITIVE. So the matcher never fired and the
    // function fell through to the catch-all `return "";` at the bottom.
    //
    // Two independent instruments, both in the 2026-10-21-121502-eden-mgrprobe4
    // archive, show the value never arriving:
    //
    //   1. The guest's own log line, with the brackets EMPTY:
    //        ordinal=779 NimbleManager::GetEADeviceId []
    //      The format string is the guest's, at .rodata 0x453fa5:
    //      "NimbleManager::GetEADeviceId [%s]".
    //   2. The port's own per-call trace of the call it served:
    //        phase=jni-obj ... method=getEADeviceId ret=jstring-fake
    //      The NAME the port was handed is lower-case. The guest's JNI name
    //      literal is at .rodata 0x423404 ("getEADeviceId").
    //
    // And the value WAS in the binary: the deployed NRO (built 2026-10-21
    // 12:14:49, from the commit that added it) contains the literal
    // "rr3-switch-device-000000000001" exactly once. A build that contains the
    // value and still hands the guest an empty string is a NAME-MATCHING
    // defect, not a build defect. That is why this file could look correct and
    // still produce "[]".
    //
    // WHY THE VALUE IS NOW ALL DIGITS
    // --------------------------------
    // The old value started with 'r', so ANY integer parse of it -- atoi,
    // strtol, std::stoi -- yields 0, and 0 is the guest's own "unset" value
    // (com.ea.nimble.NimbleTrackingImplBase.java:511 and :514 treat the device
    // id "0" as invalid). The value is therefore all decimal digits, so it
    // survives both readings: as an opaque string it is non-empty and non-"0",
    // and as a number it is non-zero.
    //
    // The shape is not invented. The guest prints its Cloudcell identity as an
    // unsigned 32-bit decimal -- "CC: AUTH INFO [MemberId: %u]" (guest .rodata
    // 0x3b7674) -- and the port's own fake authenticate response carries a
    // uint32 member id (native-switch/source/jni_compat/classes/
    // cc_cloudcell_auth.h). So a decimal string whose value fits in a u32 is
    // the shape the guest's own code uses for its identity.
    //
    // STABILITY: the value is a compile-time constant, so it is the same on
    // every run and on every card. The guest may persist it; a value that
    // changed between runs would make a persisted copy look like a different
    // device.
    //
    // WHAT THIS IS NOT
    // ----------------
    // This is the Nimble/Synergy TELEMETRY device id (com.ea.nimble), not the
    // Cloudcell account device id. The u32 at cc::Cloudcell+0x4b8 is a
    // different thing: a full-image scan of the guest's .text finds exactly two
    // accesses to that field on a Cloudcell base -- the constructor zeroing it
    // (0x1cbe580) and the one read that prints "CC: Invalid DeviceId!"
    // (0x1cbf1c4) -- and no writer at all. The port's own note in
    // cc_cloudcell_auth.h says the same thing from the other side: the device
    // id is SERVER-ISSUED, and the fake authenticate response carries the
    // member id (1u, the value the guest compares against its read-only
    // constant of 1 at guest raw 0x600f30).
    //
    // So this answer is a genuine defect fix -- the value has never once been
    // delivered -- but it is NOT the thing that fills Cloudcell+0x4b8. It is
    // fixed here so that the next run can falsify that cleanly: with a
    // delivered, non-empty, non-zero-parsing device id, a surviving "CC:
    // Invalid DeviceId!" proves the device id is not the cause.
    if (rawEquals(name, "getEADeviceId") || rawEquals(name, "GetEADeviceId")) {
        return "1000000001";
    }
    // getSynergyId has the SAME defect and the SAME spelling: the guest asks
    // for "getSynergyId" (guest .rodata 0x42340f) and the port matched
    // "GetSynergyId", so the guest logged "NimbleManager::GetSynergyId []" with
    // empty brackets too (ordinal 780). The Synergy anonymous id is the other
    // half of the same server-issued pair (the EA device id and the anon uid),
    // and the Java rejects "0" for it as well, so it gets the same numeric
    // shape. It is a DIFFERENT value from the device id, because that is what
    // the server sends: two fields, two ids.
    if (rawEquals(name, "getSynergyId") || rawEquals(name, "GetSynergyId")) {
        return "2000000002";
    }
    return "";
}

int32_t platformIntForMethod(const char* name) {
    if (name == nullptr) return 0;
    if (rawEquals(name, "getCpuCount")) return 4;
    if (rawEquals(name, "getCpuSpeed")) return 1020;
    if (rawEquals(name, "getApiLevel")) return 35;
    if (rawEquals(name, "getSystemMediaVolume")) return 80;
    if (rawEquals(name, "getAppInstallTime")) return 0;
    if (rawEquals(name, "getScreenRotation")) return 0;
    // ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE 閳?Switch default layout.
    if (rawEquals(name, "getScreenOrientation")) return 2;
    if (rawEquals(name, "getAppMemoryUsage")) return 256 * 1024 * 1024;
    if (rawEquals(name, "getAppMemoryFree")) return 1536 * 1024 * 1024;
    // The screen size the port reports.  MEASURED 2026-10-28: the guest's own
    // log prints "Res base: 1280x720", and that is the size its GUI atlas
    // filter compares against -- so 2048x1536 is dropped before the sort and
    // the HD tree on the card is never a candidate.  rr3-screen.txt can
    // override it; absent that file this is the value this port has always
    // answered.  See rr3/gfx_backend.hpp.
    if (rawEquals(name, "getScreenWidth")) {
        const int override = gfxScreenWidthOverride();
        return override > 0 ? override : 1280;
    }
    if (rawEquals(name, "getScreenHeight")) {
        const int override = gfxScreenHeightOverride();
        return override > 0 ? override : 720;
    }
    if (rawEquals(name, "getScreenDPI")) return 160;
    // Platform.getScreenSize(): Configuration.screenLayout & 15.
    // 3 == Configuration.SCREENLAYOUT_SIZE_LARGE (matches getScreenSizeName).
    if (rawEquals(name, "getScreenSize")) return 3;
    // Platform.getExternalStorageState(): 2 = Environment.MEDIA_MOUNTED,
    // 1 = mounted_ro, 0 = anything else. Host has mounted storage.
    if (rawEquals(name, "getExternalStorageState")) return 2;
    if (rawEquals(name, "getTotalMemory")) return 2047 * 1024 * 1024;
    if (rawEquals(name, "GetAudioFramesPerBuffer")) return 1024;
    if (rawEquals(name, "GetAudioSampleRate")) return 48000;
    if (rawEquals(name, "getGameState")) return g_gameState;
    return 0;
}

bool platformBoolForMethod(const char* name) {
    if (name == nullptr) return false;
    if (rawEquals(name, "isNotificationPermissionGranted")) return true;
    // Host owns the framebuffer continuously while the guest is running.
    if (rawEquals(name, "IsInForeground")) return true;
    if (rawEquals(name, "isInForeground")) return true;
    // Treat cloudcell local data as available so the post-hideSplash path
    // can finish and request menu assets.
    if (rawEquals(name, "isDataAvailable")) return true;
    // Empty Java collections: HashMap.keySet().iterator() must terminate.
    if (rawEquals(name, "hasNext")) return false;
    if (rawEquals(name, "isEmpty")) return true;
    // THE NETWORK ANSWER, and it is TRUE.
    //
    // This table, not rr3_Platform.cpp's platform_is_network_available, is what
    // answers the guest: slot 118 (jniCallStaticBooleanMethodV) returns
    // platformBoolForMethod(name) and never consults the ManagedMethod table,
    // so a static boolean is answered here or not at all (the note further
    // down says the same thing about GetInfo.IsInitialized).  The managed
    // registration in jni_compat/classes/rr3_Platform.cpp is therefore
    // unreachable for this call, and the two must be kept in agreement.
    //
    // WHY TRUE, when the Switch has no radio and the port refuses every
    // non-loopback connect():
    //
    // Because this process IS the network for this guest.  The guest's own
    // HTTP requests are answered here, at the JNI layer, out of the local
    // data volumes -- measured, archive 20261021-155728-eden-aliasfix:
    //
    //   CC: [2] POST request [https://connect-dev-ss.cloudcell.com:443/CC_Sync.php]
    //   CC: [2] POST complete [Succeeded=True]
    //   CC: Device Id: 1001
    //
    // so "is there a network" has to mean "will my requests be answered", and
    // for this port the answer is yes.
    //
    // WHAT FALSE COST, measured over 19 identical cycles in that same 300 s
    // run:
    //
    //   AssetDownloadService::ShowNoWifiMessage
    //   nBytesToDownload = 4629803
    //   AssetDownloadService:: ShowConsentMessage - No connection available
    //   AssetDownloadService::ConsentToDownload
    //   CheckNetworkAvailability::Network interface Network is NOT available
    //   CheckNetworkAvailability::hasMobileConnection = 0
    //   CheckNetworkAvailability::hasUnmeteredConnection = 0
    //   CheckNetworkAvailability::m_downloadConsentState = 1
    //
    // The consent flag was ALREADY 1 -- the guest asked, the port's alert
    // answer was accepted ("ConsentToDownload"), the consent state was set --
    // so consent was never the blocker.  The only thing between the guest and
    // its asset set was this answer, and the no-wifi alert was delivered on
    // the FRAME path (cloudcell_pump site=alert-inline, then
    // openNetworkSettings) 19 times in 300 s.
    //
    // WHAT THE GUEST DOES WITH TRUE (its own string table):
    //
    //   CC_AssetManager_Class::StartListDownload()
    //   CC_AssetManager_Class::AssetDownloadError() : Downloading from CDN has
    //       failed! Reverting to Cloudcell server. Asset (%s) %s
    //   CC_AssetManager_Class::AssetDownloadError() : Downloading from CDN has
    //       failed! NO Cloudcell Fallback server. Asset (%s) %s
    //   /assetman/assetManDownloadPackHash.php     (the Cloudcell fallback)
    //   firemonkeys.akamaized.net                  (the CDN)
    //   GetAssetsDownloadPath / ProcessAssetServerData
    //
    // The CDN is NOT reachable -- the connect() policy is frozen by the
    // session gate -- so the reachable endpoint is the Cloudcell one, and
    // this port answers Cloudcell requests.  A request this port cannot
    // answer is NOT answered: cc_http_request.cpp logs "readable body,
    // unknown shape: not answered" rather than guessing.  TRUE therefore
    // means "the guest's requests are answered by this process", NOT "the
    // internet is reachable" and NOT "the asset download succeeded".
    if (rawEquals(name, "isNetworkAvailable")) return true;
    if (rawEquals(name, "isMobileDataAvailable")) return false;
    if (rawEquals(name, "isNetworkSettingsShown")) return false;
    if (rawEquals(name, "hasCameraPermission")) return false;
    // extractRes is boolean in Platform.java; assets already live on sdmc.
    if (rawEquals(name, "extractRes")) return true;

    // ---- com/firemonkeys/cloudcellapi/util/GetInfo ----
    //
    // WHY THIS FUNCTION AND NOT THE ManagedMethod table
    // ---------------------------------------------------
    // jniCallStaticBooleanMethodV (slot 118, jni_bridge.cpp) answers a STATIC
    // boolean from platformBoolForMethod() alone. It does NOT consult the
    // ManagedMethod table, so the static registrations in
    // jni_compat/classes/cloudcell_compat.cpp are unreachable for a static
    // call: a static boolean on this port is answered here or not at all.
    //
    // Two independent instruments:
    //   1. Source: slot 118's body is "setGameState" plus
    //      "return platformBoolForMethod(name) ? 1u : 0u" -- there is no
    //      managedMethodFor() lookup anywhere in it, while the INSTANCE path
    //      (jniCallBooleanMethodV) does have one and is what writes the
    //      "phase=cc-dispatch-bool ... -> N" lines.
    //   2. Runtime: archive 20261021-133715-eden-getinfo2, a full 300 s run,
    //      has 16197 "GetStaticMethodID IsInitialized" lookups from the guest
    //      and ZERO "cc-dispatch-bool" lines naming GetInfo. The instance path
    //      would have logged every one of them.
    //
    // WHAT THE GUEST USES IT FOR
    // --------------------------
    // guest 0x1cc0d14 is cc::DeviceInfo::IsAdvertiserInitialized (its own
    // assertion names it, DeviceInfo.cpp:587). It does FindClass(
    // "com/firemonkeys/cloudcellapi/util/GetInfo"), GetStaticMethodID(
    // "IsInitialized", "()Z") and uses the answer as "the advertiser is
    // initialised". The guest asks it roughly 54 times a second.
    //
    // THE HONEST VALUE
    // ----------------
    // reverse/java/sources/com/firemonkeys/cloudcellapi/util/GetInfo.java:
    //
    //   public static boolean IsInitialized() { return ms_bInitialized; }
    //   ...
    //   for (int i = 0; i < 5; i++) { try { ...; break; } catch (...) { ... } }
    //   GetInfo.ms_bInitialized = true;
    //
    // ms_bInitialized is set true at the END of the advertising-id thread,
    // unconditionally -- whether or not the id could be fetched. On a device
    // WITHOUT Google Play Services (i.e. this port) the real Java ends up with
    // ms_bInitialized == true as well. TRUE is therefore what the genuine
    // code produces here, not a convenience; FALSE is a permanent wait for
    // an advertiser that can never exist.
    //
    // The other two are equally unambiguous:
    //   GetIsChinaBuild()  -> GetPackageName().endsWith("_cn"); the port's
    //                         package is "com.ea.games.r3_row", so FALSE.
    //   GetIsRunningOnTv() -> UiModeManager.getCurrentModeType() == 4; a
    //                         Switch is not an Android TV, so FALSE.
    //
    // GetVolume() is deliberately NOT answered here: its honest offline value
    // is genuinely ambiguous (there is no Android AudioManager behind this
    // port -- the audio path is the FMOD shim -- and 0 would mean "muted"
    // while 7 would mean "a typical Android max", and neither is measured).
    // It is looked up twice in a run, so the gap is harmless, and a guess
    // here would be worse than the gap.
    if (rawEquals(name, "IsInitialized")) return true;
    if (rawEquals(name, "GetIsChinaBuild")) return false;
    if (rawEquals(name, "GetIsRunningOnTv")) return false;
    return false;
}

uintptr_t jniObjectForMethod(uintptr_t methodId) {
    const char* name = jniMethodName(methodId);
    if (name == nullptr) {
        // A methodId with no record behind it -- GetMethodID never ran for it, or
        // the record table wrapped past kMaxJniMethods. This return sits ABOVE
        // the catch-all further down, which is why two rounds of work on the
        // catch-all could not move the handle the dispatch interlock refuses:
        // this path returns before the catch-all is ever reached, and being
        // uninstrumented it also left the registry holding only the install-time
        // label, so the log could not say so.
        registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeObjectObject),
                           "jniObjectForMethod/no-such-method");
        return reinterpret_cast<uintptr_t>(&g_fakeObjectObject);
    }
    // Fallback for methods jniNamedObjectForMethod did not claim, and for any
    // call path that has no argument list to read a requested name from. Stable
    // dummy: native C++ stores the handle and calls void methods on it
    // (setThresholdLevel/writeWithTitle). Returning null made the C++ cloudcell
    // path skip work that gates the menu asset load.
    //
    // The name-keyed getComponent/loadClass case is intercepted before we get
    // here on both CallObjectMethodV and CallStaticObjectMethodV; the branch
    // below only fires if a name was missing or unparseable, where the shared
    // sentinel is the right answer (one object, not a per-call fresh one).
    if (rawEquals(name, "getComponent") || rawEquals(name, "GetComponent")) {
        return fakeObjectHandle(name);
    }
    if (rawEquals(name, "createAnalytics") || rawEquals(name, "createGluAds") ||
        rawEquals(name, "createCustomerSupport") ||
        rawEquals(name, "getClassLoader") || rawEquals(name, "loadClass") ||
        rawEquals(name, "getCustomProperties") || rawEquals(name, "keySet") ||
        rawEquals(name, "iterator") || rawEquals(name, "put")) {
        return fakeObjectHandle(name);
    }
    if (jniMethodReturnsString(methodId)) {
        return makeJniString(platformStringForMethod(name));
    }
    // The catch-all: every object-returning method this port does not recognise
    // currently hands the guest the ONE shared sentinel &g_fakeObjectObject.
    //
    // That default is already known to be hazardous, and the same file records
    // why: the getComponent case above was changed to return nullptr because
    // "returning a non-null fake made Java call methods on a sentinel and stall
    // cloudcell init". A shared sentinel is worse than a per-call fresh one,
    // because three different services (createAnalytics, createGluAds,
    // createCustomerSupport) all receive the SAME object and the guest cannot
    // tell them apart.
    //
    // A/B 2026-10-04, RESULT NULL. Archive 20261004-182328-nullobj against
    // 20261004-181653-opensize-clean:
    //
    //                        baseline   null returned
    //   Corrupted JSON config      1              1
    //   startMusic disabled       2              2
    //   LoadReadOnlyMappedFile    6              6
    //   mmap ok                 124            124
    //   glShaderSource           92             92
    //   jni-static-obj           29             29
    //   stat-path              1261           1260
    //
    // So the shared sentinel is not what stalls the guest either, and the
    // getComponent precedent does NOT generalise to the catch-all. Kept at 0,
    // which is the pre-investigation behaviour.
    //
    // That is the third consecutive null result on "something we hand the guest
    // during init is wrong" -- after the zero-byte stubs and after
    // GetStringValueFromRemoteConfig. Taken together they say the guest's
    // "downloading" state and its config parse failure are internal to the
    // guest, not caused by anything the host returns. The remaining
    // discriminators are the guest's own PC and what real hardware draws, and
    // Eden supplies neither.
#ifndef RR3_NULL_UNKNOWN_OBJECTS
#define RR3_NULL_UNKNOWN_OBJECTS 0
#endif
    if (RR3_NULL_UNKNOWN_OBJECTS != 0) {
        return 0;
    }
    // REVERTED 2026-10-19. Returning a class-carrying pool object here was
    // tried on the hypothesis that this catch-all produced the AndroidAccountManager
    // handle the dispatch interlock refuses. Archive 20261019-161312-ccreal2
    // refuted both halves: frames fell 16320 -> 120, and with the label
    // refinement fixed the refusal still named sentinel/g_fakeObjectObject, so
    // this was never the producer.
    //
    // The instrument could not see the change before that fix, so the earlier
    // ccreal1 result was uninterpretable in both directions. Now it is.
    registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeObjectObject),
                       "jniObjectForMethod/catch-all-sentinel");
    return reinterpret_cast<uintptr_t>(&g_fakeObjectObject);
}

uintptr_t jniGetVersion() {
    return 0x00010006;  // JNI_VERSION_1_6
}

uintptr_t jniReturnZero() {
    return 0;
}

uintptr_t jniNoop() {
    return 0;
}

// A bounded trace of the RESPONSE-HEADER walk, so a run can say what the
// guest's native headerCallback (guest raw 0x1ce4348) actually asked the port
// for. The guest binds "keySet", "iterator", "hasNext", "next", "get" and
// "size" and walks the java.util.Map the port handed it; if any of those
// steps does not appear here, the guest never got that far, and the server
// time cannot have been read.
bool ccHeaderTrace(const char* what, const char* a, const char* b) {
    static unsigned s_lines = 0;
    if (s_lines >= 24) {
        return false;
    }
    ++s_lines;
    char line[224];
    __builtin_snprintf(line, sizeof(line), "%s %s %s", what,
                       a != nullptr ? a : "-", b != nullptr ? b : "-");
    guestViewWideLog("cc-hdr", 0, 0, line);
    return true;
}

uintptr_t jniFindClass(uintptr_t /*env*/, const char* name) {
    ScopedJniTimer jniTimer;
    // The Java side of a native-bound class runs once, a couple of seconds
    // after the guest registers its natives. Driven from a JNI call because
    // that is where the guest's own thread and the guest TLS are available.
    jniNativeJavaSideTick();
    if (name != nullptr && name[0] == 'j' && name[5] == '/') {
        ccHeaderTrace("FindClass", name, nullptr);
    }
    bool created = false;
    const uintptr_t handle = classHandleFor(name, &created);
    if (created || rr3::gfxPerCallLog()) {
        rawLog("[jni] FindClass ");
        rawLog(name);
        rawLog("\n");
    }
    return handle;
}

uintptr_t jniGetObjectClass(uintptr_t /*env*/, uintptr_t object) {
    // A Font receiver reports the Font class the guest itself named, so a
    // GetObjectClass -> GetFieldID round trip binds to the same class record
    // the FindClass did. Everything else keeps the shared sentinel.
    if (asFontObject(object) != nullptr) {
        const uintptr_t fontClass = fontClassHandle();
        if (fontClass != 0) {
            return fontClass;
        }
    }
    // objid=1: the object was built by newFakeObject and carries its class in
    // the header behind it. Without this, every non-Font instance method --
    // login, setUserIdentifier, the ones the "Invalid DeviceId!" line is
    // about -- arrives with class=(none) and only reaches a facade through a
    // name-only guess.
    const FakeObjectHeader* header = fakeObjectHeaderFor(object);
    if (header != nullptr && header->clazz != 0) {
        return header->clazz;
    }
    return reinterpret_cast<uintptr_t>(&g_fakeClassObject);
}

uintptr_t jniGetMethodID(uintptr_t /*env*/, uintptr_t clazz,
                         const char* name, const char* signature) {
    ScopedJniTimer jniTimer;
    ++g_jniMethodBindings;
    if (name != nullptr &&
        (rawEquals(name, "keySet") || rawEquals(name, "iterator") ||
         rawEquals(name, "hasNext") || rawEquals(name, "next") ||
         rawEquals(name, "get") || rawEquals(name, "size"))) {
        ccHeaderTrace("GetMethodID", name, signature);
    }
    bool created = false;
    const uintptr_t id = rememberJniMethod(clazz, name, signature, false, &created);
    if (created || rr3::gfxPerCallLog()) {
        rawLog("[jni] GetMethodID ");
        rawLog(name);
        rawLog("\n");
    }
    return id;
}

uintptr_t jniGetStaticMethodID(uintptr_t /*env*/, uintptr_t clazz,
                               const char* name, const char* signature) {
    ScopedJniTimer jniTimer;
    ++g_jniMethodBindings;
    bool created = false;
    const uintptr_t id = rememberJniMethod(clazz, name, signature, true, &created);
    if (created || rr3::gfxPerCallLog()) {
        rawLog("[jni] GetStaticMethodID ");
        rawLog(name);
        rawLog("\n");
    }
    return id;
}

uintptr_t jniGetFieldID(uintptr_t /*env*/, uintptr_t clazz,
                        const char* name, const char* /*signature*/) {
    ScopedJniTimer jniTimer;
    bool created = false;
    const uintptr_t id = rememberJniField(clazz, name, &created);
    if (created || rr3::gfxPerCallLog()) {
        rawLog("[jni] GetFieldID ");
        rawLog(name);
        rawLog("\n");
    }
    return id;
}

int32_t jniGetIntField(uintptr_t /*env*/, uintptr_t object, uintptr_t fieldId) {
    ScopedJniTimer jniTimer;
    if (object == 0) {
        return 0;
    }
    // Font first: the int metrics are bmpLeft/bmpTop/bmpWidth/bmpHeight/
    // bmpPitch, and the tag keeps this disjoint from the TextureInfo branch.
    FakeFont* font = asFontObject(object);
    if (font != nullptr) {
        return fontIntField(font, jniFieldName(fieldId));
    }
    // GlyphVector: the guest reads texId, texWidth, texHeight and numLines
    // back out of the object it just initialised.
    int32_t glyphValue = 0;
    if (glyphvector::readIntField(object, jniFieldName(fieldId), &glyphValue)) {
        return glyphValue;
    }
    const uintptr_t texStart = reinterpret_cast<uintptr_t>(&g_textureInfos[0]);
    const uintptr_t texEnd = reinterpret_cast<uintptr_t>(&g_textureInfos[kMaxTextureInfos]);
    if (object >= texStart && object < texEnd &&
        ((object - texStart) % sizeof(FakeTextureInfo)) == 0) {
        mutexLock(&g_textureInfoMutex);
        const FakeTextureInfo snap = *reinterpret_cast<const FakeTextureInfo*>(object);
        mutexUnlock(&g_textureInfoMutex);
        if (snap.magic == kTextureInfoMagic) {
            const char* name = jniFieldName(fieldId);
            if (name == nullptr) return 0;
            if (rawEquals(name, "texId")) return snap.texId;
            if (rawEquals(name, "width")) return snap.width;
            if (rawEquals(name, "height")) return snap.height;
            if (rawEquals(name, "texWidth")) return snap.texWidth;
            if (rawEquals(name, "texHeight")) return snap.texHeight;
        }
    }
    return 0;
}

// GetFloatField (slot 102). This slot had no implementation at all, so all
// eleven of Font's float fields (ascent, descent, height, top, bottom, leading,
// glyphOffX, glyphOffY, glyphWidth, glyphHeight, glyphAdvance) were being read
// through jniSlotStub and answering 0.0f. Font.java declares every one of them
// float, so they cannot be served by GetIntField; the slot has to exist for the
// object to be self-consistent at all.
float jniGetFloatField(uintptr_t /*env*/, uintptr_t object, uintptr_t fieldId) {
    ScopedJniTimer jniTimer;
    FakeFont* font = asFontObject(object);
    if (font == nullptr) {
        // GlyphVector: offsetX, offsetY, boundsW, boundsH, pixelBoundsW and
        // pixelBoundsH are the six float fields the guest reads back after
        // initWithParagraph.
        float glyphValue = 0.f;
        if (glyphvector::readFloatField(object, jniFieldName(fieldId), &glyphValue)) {
            return glyphValue;
        }
        return 0.f;
    }
    return fontFloatField(font, jniFieldName(fieldId));
}

uintptr_t jniNewGlobalRef(uintptr_t /*env*/, uintptr_t object) {
    retainFakeObject(object, true);
    retainByteArray(object, true);
    return object;
}

void jniDeleteGlobalRef(uintptr_t /*env*/, uintptr_t object) {
    releaseFakeObject(object, true);
    releaseByteArray(object, true);
}

uintptr_t jniNewLocalRef(uintptr_t /*env*/, uintptr_t object) {
    ScopedJniTimer jniTimer;
    retainFakeObject(object, false);
    retainByteArray(object, false);
    return object;
}

void jniDeleteLocalRef(uintptr_t /*env*/, uintptr_t object) {
    releaseFakeObject(object, false);
    releaseByteArray(object, false);
}

uintptr_t jniIsSameObject(uintptr_t /*env*/, uintptr_t a, uintptr_t b) {
    ScopedJniTimer jniTimer;
    return a == b ? 1u : 0u;
}

uintptr_t jniNewStringUTF(uintptr_t /*env*/, const char* bytes) {
    ScopedJniTimer jniTimer(JniBucket::String, "NewStringUTF");
    if (rr3::gfxPerCallLog()) {
        rawLog("[jni] NewStringUTF ");
        rawLog(bytes);
        rawLog("\n");
    }
    return makeJniString(bytes);
}

// UTF-16LE -> UTF-8.
//
// The guest's strings arrive through NewString (slot 163), whose buffer is a
// sequence of UTF-16 code units. Surrogate pairs are joined; a lone surrogate
// becomes U+FFFD, because a Java String cannot hold one and the glyph raster
// needs a code point it can look up.
size_t decodeUtf16ToUtf8(const uint16_t* chars, int32_t count, char* out,
                          size_t capacity) {
    if (out == nullptr || capacity == 0) {
        return 0;
    }
    size_t written = 0;
    if (chars != nullptr) {
        for (int32_t index = 0; index < count; ++index) {
            uint32_t code = chars[index];
            if (code >= 0xD800 && code <= 0xDBFF && index + 1 < count) {
                const uint32_t low = chars[index + 1];
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    ++index;
                }
            }
            if (code >= 0xD800 && code <= 0xDFFF) {
                code = 0xFFFD;
            }
            size_t needed = 1;
            if (code >= 0x10000) {
                needed = 4;
            } else if (code >= 0x800) {
                needed = 3;
            } else if (code >= 0x80) {
                needed = 2;
            }
            if (written + needed >= capacity) {
                break;
            }
            if (needed == 1) {
                out[written++] = static_cast<char>(code);
            } else if (needed == 2) {
                out[written++] = static_cast<char>(0xC0 | (code >> 6));
                out[written++] = static_cast<char>(0x80 | (code & 0x3F));
            } else if (needed == 3) {
                out[written++] = static_cast<char>(0xE0 | (code >> 12));
                out[written++] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out[written++] = static_cast<char>(0x80 | (code & 0x3F));
            } else {
                out[written++] = static_cast<char>(0xF0 | (code >> 18));
                out[written++] = static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                out[written++] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out[written++] = static_cast<char>(0x80 | (code & 0x3F));
            }
        }
    }
    out[written] = '\0';
    return written;
}

// Slot 163 is NewString -- a UTF-16 buffer plus a length -- NOT NewStringUTF.
//
// MEASURED 2026-10-24 from libRealRacing3.so, in the guest's own GlyphVector
// path. The slot is loaded and CALLED DIRECTLY there (it is not one of the
// lazy pointer caches), so the argument setup is visible:
//
//   initWithParagraph path, guest 0x12a7758..0x12a77b8
//       sxtw  x8, w0            ; w0 = the character count
//       adds  x8, x8, x8        ; x8 = count * 2  -> TWO BYTES PER CHARACTER
//       csinv x0, x8, xzr, lo   ; malloc(count * 2)
//       ...                    ; the game's string object writes UTF-16 into it
//       ldr   x8, [x22]         ; the game's string object
//       ldr   x8, [x8, #0x28]   ; -> the length
//       blr   x8
//       ldr   x8, [x22]
//       mov   w2, w0            ; w2 = the character count
//       mov   x1, x24           ; x1 = the UTF-16 buffer
//       ldr   x8, [x8, #0x518]  ; 0x518 / 8 = 163
//       blr   x8                ; NewString(env, chars, count)
//
//   init path, guest 0x12a75ac..0x12a75c0: the same three arguments.
//
// THREE arguments are set up, and the buffer is allocated at TWICE the count,
// so x1 is a UTF-16 buffer of x2 code units. JNI slot 163 is
// NewString(const jchar* unicode, jsize len); NewStringUTF is slot 167.
//
// The table numbering is corroborated by two other slots the same code uses:
// 0x320 (slot 100) is GetIntField and 0xb8 (slot 23) is DeleteLocalRef, and
// the guest uses them exactly where those two functions belong.
//
// THE PORT GOT THIS WRONG, AND IT IS THE REASON THE TEXT IS GARBAGE.
// The port answered slot 163 with a UTF-8 reader, so it read the UTF-16
// buffer as a NUL-terminated C string and stopped at the first NUL byte --
// which, in UTF-16, comes after EVERY ASCII character. The runtime
// fingerprint in archive 20261024-030340-eden-glyph5 is exact: nine different
// UI labels arrived as one character each ("S" for START, "C" for CONTINUE,
// "A", "T", "1", "0", "2", "9", "7"), and the CJK labels arrived as mojibake
// whose bytes are the raw UTF-16 code units.
//
// THE GUARD: an argument that is one of this port's own jstring handles is
// not a character buffer. Reading it as one would be a wild pointer read, so
// such an argument is answered with the stub's null instead.
uintptr_t jniNewStringSlot163(uintptr_t env, const uint16_t* chars, int32_t count) {
    ScopedJniTimer jniTimer(JniBucket::String, "NewStringSlot163");
    if (chars == nullptr) {
        return 0;
    }
    const uintptr_t value = reinterpret_cast<uintptr_t>(chars);
    const uintptr_t tableLow =
        reinterpret_cast<uintptr_t>(&g_jniStrings[0]);
    const uintptr_t tableHigh =
        reinterpret_cast<uintptr_t>(&g_jniStrings[kMaxJniStrings]);
    if (value == reinterpret_cast<uintptr_t>(&g_fakeStringObject) ||
        (value >= tableLow && value < tableHigh)) {
        return 0;
    }
    if (count < 0) {
        count = 0;
    }
    // Cap code units to the table's UTF-8 buffer capacity so a wild count
    // cannot turn into an out-of-bounds read.
    constexpr int32_t kMaxCodeUnits = 2048;
    if (count > kMaxCodeUnits) {
        count = kMaxCodeUnits;
    }
    char utf8[sizeof(g_jniStrings[0].value)];
    const size_t length = decodeUtf16ToUtf8(chars, count, utf8, sizeof(utf8) - 1);
    const uintptr_t handle = makeJniStringN(utf8, length);
    if (perCallLogAllow("jni-utf163")) {
        // The RAW arguments and the RAW bytes, so the log can be checked
        // against the guest's own count instead of against a strlen.
        char raw[48];
        size_t shown = 0;
        for (int32_t i = 0; i < count && shown < sizeof(raw) - 4; ++i) {
            const uint16_t unit = chars[i];
            shown += static_cast<size_t>(__builtin_snprintf(
                raw + shown, sizeof(raw) - shown, "%04X ", unit));
        }
        raw[shown] = '\0';
        char details[288];
        __builtin_snprintf(details, sizeof(details),
                           "slot=163 NewString units=%d utf8Bytes=%u raw=[%.100s] text=%.100s",
                           count, (unsigned)length, raw, utf8);
        guestViewWideLog("jni-utf163", 0, handle, details);
    }
    (void)env;
    return handle;
}

// UTF-8 -> UTF-16LE encoder for JNI GetStringLength (slot 164) and
// GetStringChars (slot 165). Without these slots, native callers such as
// controller connection notifications read 0/NULL and drop dynamic strings
// like "Nintendo Switch Pro Controller".
size_t encodeUtf8ToUtf16(const char* utf8, uint16_t* out, size_t maxUnits) {
    if (utf8 == nullptr) {
        return 0;
    }
    size_t units = 0;
    size_t i = 0;
    constexpr size_t kMaxScanBytes = sizeof(g_jniStrings[0].value);
    while (i < kMaxScanBytes && utf8[i] != '\0') {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        uint32_t cp = 0;
        size_t extra = 0;
        if (c < 0x80u) {
            cp = c;
        } else if ((c & 0xE0u) == 0xC0u) {
            cp = c & 0x1Fu;
            extra = 1;
        } else if ((c & 0xF0u) == 0xE0u) {
            cp = c & 0x0Fu;
            extra = 2;
        } else if ((c & 0xF8u) == 0xF0u) {
            cp = c & 0x07u;
            extra = 3;
        } else {
            cp = 0xFFFDu;
        }
        bool valid = true;
        for (size_t k = 1; k <= extra; ++k) {
            if (i + k >= kMaxScanBytes ||
                (static_cast<unsigned char>(utf8[i + k]) & 0xC0u) != 0x80u) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (static_cast<unsigned char>(utf8[i + k]) & 0x3Fu);
        }
        if (!valid) {
            cp = 0xFFFDu;
            i += 1;
        } else {
            i += extra + 1;
        }
        if (cp <= 0xFFFFu) {
            if (out != nullptr) {
                if (units + 1 >= maxUnits) break;
                out[units] = static_cast<uint16_t>(cp);
            }
            ++units;
        } else if (cp <= 0x10FFFFu) {
            if (out != nullptr) {
                if (units + 2 >= maxUnits) break;
                const uint32_t v = cp - 0x10000u;
                out[units] = static_cast<uint16_t>(0xD800u + (v >> 10));
                out[units + 1] = static_cast<uint16_t>(0xDC00u + (v & 0x3FFu));
            }
            units += 2;
        }
    }
    if (out != nullptr && maxUnits > 0) {
        out[units < maxUnits ? units : maxUnits - 1] = 0;
    }
    return units;
}

constexpr size_t kUtf16RingSlots = 64;
constexpr size_t kUtf16RingUnits = 2048;
uint16_t g_jniUtf16Ring[kUtf16RingSlots][kUtf16RingUnits]{};
std::atomic<size_t> g_jniUtf16Cursor{0};

int32_t jniGetStringLength(uintptr_t /*env*/, uintptr_t string) {
    ScopedJniTimer jniTimer(JniBucket::String, "GetStringLength");
    const char* utf8 = jniStringValue(string);
    return static_cast<int32_t>(encodeUtf8ToUtf16(utf8, nullptr, kUtf16RingUnits));
}

uintptr_t jniGetStringChars(uintptr_t /*env*/, uintptr_t string,
                            uintptr_t isCopy) {
    ScopedJniTimer jniTimer(JniBucket::String, "GetStringChars");
    const char* utf8 = jniStringValue(string);
    const size_t slot =
        g_jniUtf16Cursor.fetch_add(1, std::memory_order_relaxed) % kUtf16RingSlots;
    uint16_t* dst = g_jniUtf16Ring[slot];
    encodeUtf8ToUtf16(utf8, dst, kUtf16RingUnits);
    if (isCopy != 0) {
        *reinterpret_cast<uint8_t*>(isCopy) = 1;  // JNI_TRUE
    }
    return reinterpret_cast<uintptr_t>(dst);
}

uintptr_t jniGetStringUTFLength(uintptr_t /*env*/, uintptr_t string) {
    ScopedJniTimer jniTimer(JniBucket::String, "GetStringUTFLength");
    return static_cast<uintptr_t>(
        rawStrlenBounded(jniStringValue(string), sizeof(g_jniStrings[0].value)));
}

uintptr_t jniGetStringUTFChars(uintptr_t /*env*/, uintptr_t string,
                               uintptr_t /*isCopy*/) {
    ScopedJniTimer jniTimer(JniBucket::String, "GetStringUTFChars");
    return reinterpret_cast<uintptr_t>(jniStringValue(string));
}

// True when the class handle is the guest's AndroidAccountManager. The guest
// spells the classpath "com/firemonkeys/cloudcellapi/AndroidAccountManager"
// (guest .rodata 0x3f42b6), so the leaf is enough.
static bool isAndroidAccountManagerClass(uintptr_t clazz) {
    const char* name = className(clazz);
    if (name == nullptr) {
        return false;
    }
    const char kLeaf[] = "AndroidAccountManager";
    for (const char* p = name; *p != '\0'; ++p) {
        const char* q = p;
        const char* k = kLeaf;
        while (*k != '\0' && *q != '\0' && *k == *q) {
            ++k;
            ++q;
        }
        if (*k == '\0') {
            return true;
        }
    }
    return false;
}

uintptr_t jniNewObjectV(uintptr_t /*env*/, uintptr_t clazz,
                        uintptr_t methodId, void* args) {
    ScopedJniTimer jniTimer;
    // MEASURED 2026-10-21: this path used to ignore the method id and the
    // argument block entirely, so a guest NewObject(clazz, ctorId, ...) could
    // never store anything, and a run could not say which slot the guest had
    // asked for. One capped line for the class that matters.
    if (isAndroidAccountManagerClass(clazz)) {
        static unsigned s_aamNewObjectLines = 0;
        if (s_aamNewObjectLines < 8) {
            ++s_aamNewObjectLines;
            const char* mname = jniMethodName(methodId);
            const uint64_t* raw = static_cast<const uint64_t*>(args);
            char details[256];
            __builtin_snprintf(details, sizeof(details),
                               "class=%s method=%s mid=0x%llx block=%p w0=0x%llx "
                               "w1=0x%llx",
                               className(clazz) != nullptr ? className(clazz) : "?",
                               mname != nullptr ? mname : "(null)",
                               (unsigned long long)methodId, args,
                               raw != nullptr ? (unsigned long long)raw[0] : 0ull,
                               raw != nullptr ? (unsigned long long)raw[1] : 0ull);
            guestViewWideLog("jni-newobject", (unsigned long long)methodId,
                             (unsigned long long)clazz, details);
        }
    }

    // The one class the guest constructs and then calls instance methods on.
    // Everything else keeps the shared sentinel unless objid=1.
    const uintptr_t fontClass = fontClassHandle();
    if (fontClass != 0 && clazz == fontClass) {
        // A Font per NewObjectV, so every (face, style, size) keeps its own
        // parameters. The guest creates 149 of them and hands each one to the
        // GlyphVector that uses it; one shared Font sized every paragraph from
        // whichever Font was created last.
        return reinterpret_cast<uintptr_t>(allocateFakeFont());
    }
    if (::rr3::gfxObjectIdentity()) {
        const uintptr_t instance = newFakeObject(clazz);
        // GlyphVector carries its ten Java-visible fields in the pool slot,
        // so the slot has to be stamped before the guest reads them back.
        glyphvector::onNewObject(clazz, instance);
        return instance;
    }
    registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeObjectObject),
                       "jniNewObjectV/shared-sentinel");
    return reinterpret_cast<uintptr_t>(&g_fakeObjectObject);
}

// Generic entry/exit marker for the other two object-calling bridge sites, so
// the whole triple {CallObjectMethodV, CallStaticObjectMethodV, CallVoidMethodV}
// is covered. Added 2026-10-05 after the run named getCpuName as the last
// static call AND showed it returning: the census reported `enters=1199
// exited=0`, and only these three handlers call censusNoteImportFrom, so the
// LR ring -- which the wedge attribution rests on -- can be stale for any
// handler that does not report. A marker on entry and one on exit is the only
// way to tell "this call hung" from "the call after it never happened".
static constexpr unsigned kJniPairBudget = 4096;
static std::atomic<unsigned> g_jniPairEntryBudget{kJniPairBudget};
static std::atomic<unsigned> g_jniPairExitBudget{kJniPairBudget};

// Pair marks are gated behind RR3_JNI_PAIR_LOG because each is a file write on
// a path the guest hits in a loop, and the PC sampler then spends its samples
// inside this port's own name lookup instead of in the guest. Default OFF: the
// marks did not exist before 2026-10-05 and the pre-investigation behaviour is
// the correct default.
#ifndef RR3_JNI_PAIR_LOG
#define RR3_JNI_PAIR_LOG 0
#endif

// `phase` is compared in FULL. The first version compared only phase[0], and
// "enter" and "exit" both start with 'e' -- so every exit was labelled
// "jni-obj-enter", the exit budget was never selected, and the pair-log totals
// read 62 enters / 0 exits. That looked exactly like a handler that never
// returns, and it was this file's own bug, not a fact about the guest
// (archive 20261005-085156-nopairlog). A label that cannot be wrong is a label
// nobody has to re-derive.
void jniPairMark(const char* phase, const char* name, uintptr_t methodId,
                 uintptr_t value) {
#if !RR3_JNI_PAIR_LOG
    (void)phase; (void)name; (void)methodId; (void)value;
#else
    static constexpr unsigned kJniPairBudget = 4096;
    static std::atomic<unsigned> g_jniPairEnterUsed{0};
    static std::atomic<unsigned> g_jniPairExitUsed{0};
    const bool entering = phase[0] == 'e' && phase[1] == 'n';
    std::atomic<unsigned>& used = entering ? g_jniPairEnterUsed : g_jniPairExitUsed;
    const unsigned prev = used.load(std::memory_order_relaxed);
    if (prev > kJniPairBudget) {
        return;
    }
    const unsigned idx = used.fetch_add(1, std::memory_order_relaxed);
    if (idx > kJniPairBudget) {
        return;
    }
    const bool ok = idx < kJniPairBudget;
    char line[176];
    __builtin_snprintf(line, sizeof(line), "site=%s method=%s mid=0x%llx v=0x%llx",
                       phase, name != nullptr ? name : "<null>",
                       (unsigned long long)methodId, (unsigned long long)value);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        ok ? (entering ? "jni-obj-enter" : "jni-obj-exit")
                           : (entering ? "jni-obj-enter-CAPPED"
                                      : "jni-obj-exit-CAPPED"),
                        0, static_cast<unsigned long long>(methodId), line);
#endif
}

uintptr_t jniCallObjectMethodV(uintptr_t /*env*/, uintptr_t object,
                               uintptr_t methodId, void* args) {
    ScopedJniTimer jniTimer;
    const char* name = jniMethodName(methodId);
    jniTimer.set(classifyJniCall(name), name);
    const bool returnsString = jniMethodReturnsString(methodId);
    jniPairMark("enter", name, methodId, 0);
    // The response-header map, answered before every name-keyed fallback.
    //
    // The guest's native headerCallback walks the java.util.Map the port
    // hands it ("keySet", "iterator", "hasNext", "next", "get", "size"). The
    // name-keyed path below answers "keySet", "iterator" and "get" with the
    // shared dummy, which is why the map the guest built was empty and the
    // server time was never read. The facade recognises its own objects, so
    // nothing else on this path changes.
    {
        uintptr_t headerResult = 0;
        if (name != nullptr &&
            ccheaders::handleObject(object, name, &headerResult)) {
            ccHeaderTrace("hook-obj", name, "answered");
            jniPairMark("exit", name, methodId, headerResult);
            return headerResult;
        }
        if (name != nullptr && (rawEquals(name, "keySet") ||
                                rawEquals(name, "iterator") ||
                                rawEquals(name, "next") ||
                                rawEquals(name, "get"))) {
            char detail[96];
            __builtin_snprintf(detail, sizeof(detail), "obj=0x%llx",
                               (unsigned long long)object);
            ccHeaderTrace("hook-obj", name, detail);
        }
    }
    uintptr_t rawArg = 0;
    uintptr_t result = jniNamedObjectForMethod(methodId, args, &rawArg);
    const bool named = result != 0;
    if (!named) {
        result = jniObjectForMethod(methodId);
    }
    ::rr3::censusNoteImportFrom(__builtin_return_address(0), "jni:CallObjectMethod");
    // WHO RETURNED THE SENTINEL, AND FROM WHERE.
    //
    // Three rounds of guessing the producer all failed (owner1, ccreal1,
    // ccreal3), because the registry answers "what is this address" and not
    // "which call site produced it". This is the second half.
    //
    // Gated on the value rather than budgeted, so it costs one compare on the
    // hot path and logs nothing at all until the sentinel is actually handed
    // over. ra is the guest's own return address, minus the load bias, which is
    // what turns "somewhere in 33 MB" into a callable site.
    if (rr3::gfxPerCallLog() &&
        result == reinterpret_cast<uintptr_t>(&g_fakeObjectObject)) {
        const uintptr_t bias = resolveMainImageLoadBias();
        const uintptr_t ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        char details[192];
        __builtin_snprintf(details, sizeof(details),
                           "method=%s ra=rr3+%llx", name != nullptr ? name : "(null)",
                           (unsigned long long)(ra > bias ? ra - bias : ra));
        guestViewWideLog("jni-sentinel-return",
                         static_cast<unsigned long long>(methodId),
                         static_cast<unsigned long long>(ra), details);
    }
    jniPairMark("exit", name, methodId, result);
    // The census call above is the cheaper per-call tracer and it stays: it is a
    // per-thread ring, no SD card, and it is what attributes a wedge to this
    // slot. The file line below only added the name/shape payload, so it is
    // what gets the shared budget -- and the snprintf with it, since formatting
    // the details is itself per-call work on a route the guest hits in a loop.
    if (name != nullptr && perCallLogAllow("jni-obj")) {
        const char* objectKey = namedObjectKey(result);
        char details[192];
        __builtin_snprintf(details, sizeof(details),
                           "method=%s ret=%s obj=0x%llx arg=0x%llx%s%s", name,
                           jniShape(result, returnsString),
                           (unsigned long long)result, (unsigned long long)rawArg,
                           objectKey != nullptr ? " name=" : "",
                           objectKey != nullptr ? objectKey : "");
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "jni-obj", 0, static_cast<unsigned long long>(methodId),
                            details);
    }
    return result;
}

uintptr_t jniCallStaticObjectMethodV(uintptr_t /*env*/, uintptr_t /*clazz*/,
                                     uintptr_t methodId, void* args) {
    ScopedJniTimer jniTimer;
    const char* name = jniMethodName(methodId);
    jniTimer.set(classifyJniCall(name), name);
    if (name == nullptr) {
        return jniObjectForMethod(methodId);
    }
    // Full name dump: one line per call so the next device run shows the real
    // service surface instead of another GL counter. The return SHAPE is now
    // included: a stub handing back a dummy where the engine wanted a real
    // Surface/Context/window handle is the failure this has to make visible.
    // Bounded by the shared per-call budget above: the first kPerCallLogBudget
    // such calls across this file are written, the rest are counted, and
    // phase=per-call-log-cap says the cap engaged. The comment above used to
    // claim "one line per unique static call" while the code wrote one line per
    // call of any name; the budget is what actually makes it unique-ish.
    const bool returnsString = jniMethodReturnsString(methodId);

    // ENTRY LOG -- own budget, on purpose, and this is not redundancy.
    //
    // The exit log at the bottom of this function is written AFTER the
    // dispatch, so a call that never returns writes nothing, and that is
    // exactly the call whose name we need. Measured 2026-10-05, run
    // 20261005-030220-second-render: the main thread wedged inside a
    // CallStaticObjectMethodV, and the only evidence was
    //     phase=per-call-log-cap site=jni-static-obj suppressed_total=1
    // Exactly one suppressed call -- the one that hung. The instrument deleted
    // the answer at the moment it mattered, which is the second time this
    // project has lost a diagnosis to a log budget (the first was the
    // 200-line guest log cap, raised to 4000 on 2026-10-04; same bug, different
    // counter). The guest wrapper at 0xba83fc has 45 direct callers, so static
    // attribution is hopeless and the runtime name is the only instrument.
    //
    // Hence: the name goes in on the way IN, from a counter that is not shared
    // with the exit log, and exhaustion is announced on a line of its own
    // rather than by dropping the name silently.
    static constexpr unsigned kJniStaticEnterBudget = 4096;
    static std::atomic<unsigned> g_jniStaticEnterUsed{0};
    if (rr3::gfxPerCallLog() &&
        g_jniStaticEnterUsed.load(std::memory_order_relaxed) <= kJniStaticEnterBudget) {
        const unsigned idx =
            g_jniStaticEnterUsed.fetch_add(1, std::memory_order_relaxed);
        if (idx <= kJniStaticEnterBudget) {
            const bool enterOk = idx < kJniStaticEnterBudget;
            char enter[176];
            __builtin_snprintf(enter, sizeof(enter),
                               "method=%s mid=0x%llx returns=%s budget=%u", name,
                               (unsigned long long)methodId,
                               returnsString ? "string" : "object",
                               kJniStaticEnterBudget);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                enterOk ? "jni-static-enter" : "jni-static-enter-CAPPED",
                                0, static_cast<unsigned long long>(methodId), enter);
        }
    }

    uintptr_t result;
    uintptr_t rawArg = 0;
    if (rawEquals(name, "loadTextureFromMemory")) {
        result = loadTextureFromMemoryArgs(args);
        rawArg = 0xffffffffffffffffull;
    }
    else {
        result = jniNamedObjectForMethod(methodId, args, &rawArg);
        if (result == 0) {
            result = jniObjectForMethod(methodId);
            rawArg = 0xffffffffffffffffull;
        }
    }
    ::rr3::censusNoteImportFrom(__builtin_return_address(0), "jni:CallStaticObjectMethod");
    // Same probe as jniCallObjectMethodV: a sentinel return here names its own
    // guest call site, which is the half of the answer the registry cannot give.
    if (rr3::gfxPerCallLog() &&
        result == reinterpret_cast<uintptr_t>(&g_fakeObjectObject)) {
        const uintptr_t bias = resolveMainImageLoadBias();
        const uintptr_t ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        char details[192];
        __builtin_snprintf(details, sizeof(details),
                           "static method=%s ra=rr3+%llx", name,
                           (unsigned long long)(ra > bias ? ra - bias : ra));
        guestViewWideLog("jni-sentinel-return",
                         static_cast<unsigned long long>(methodId),
                         static_cast<unsigned long long>(ra), details);
    }

    // EXIT MARKER, own saturated budget, gated behind gfxPerCallLog().
    {
        static constexpr unsigned kJniStaticExitBudget = 4096;
        static std::atomic<unsigned> g_jniStaticExitUsed{0};
        if (rr3::gfxPerCallLog() &&
            g_jniStaticExitUsed.load(std::memory_order_relaxed) <= kJniStaticExitBudget) {
            const unsigned idx =
                g_jniStaticExitUsed.fetch_add(1, std::memory_order_relaxed);
            if (idx <= kJniStaticExitBudget) {
                const bool exitOk = idx < kJniStaticExitBudget;
                char exitLine[160];
                __builtin_snprintf(exitLine, sizeof(exitLine),
                                   "method=%s mid=0x%llx ret=0x%llx", name,
                                   (unsigned long long)methodId,
                                   (unsigned long long)result);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    exitOk ? "jni-static-exit" : "jni-static-exit-CAPPED",
                                    0, static_cast<unsigned long long>(methodId), exitLine);
            }
        }
    }

    if (!perCallLogAllow("jni-static-obj")) {
        return result;
    }
    const char* objectKey = namedObjectKey(result);
    char details[192];
    __builtin_snprintf(details, sizeof(details),
                       "method=%s ret=%s obj=0x%llx arg=0x%llx%s%s", name,
                       jniShape(result, returnsString),
                       (unsigned long long)result, (unsigned long long)rawArg,
                       objectKey != nullptr ? " name=" : "",
                       objectKey != nullptr ? objectKey : "");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "jni-static-obj", 0,
                        static_cast<unsigned long long>(methodId), details);
    return result;
}

// Non-V CallStaticObjectMethod (slot 114). Guest C++ often calls the
// non-variadic form through a function pointer; missing it left
// loadTextureFromMemory unanswered even after the V path existed.
uintptr_t jniCallStaticObjectMethod(uintptr_t env, uintptr_t clazz,
                                    uintptr_t methodId, ...) {
    ScopedJniTimer jniTimer;
    va_list arguments;
    va_start(arguments, methodId);
    uintptr_t result = jniCallStaticObjectMethodV(env, clazz, methodId,
                                                  &arguments);
    va_end(arguments);
    return result;
}

uintptr_t jniCallObjectMethod(uintptr_t env, uintptr_t object,
                              uintptr_t methodId, ...) {
    ScopedJniTimer jniTimer;
    va_list arguments;
    va_start(arguments, methodId);
    uintptr_t result = jniCallObjectMethodV(env, object, methodId, &arguments);
    va_end(arguments);
    return result;
}

// Non-V CallLongMethod (slot 52). No CallLongMethodV yet; answer 0.
int64_t jniCallLongMethod(uintptr_t /*env*/, uintptr_t /*object*/,
                          uintptr_t /*methodId*/, ...) {
    ScopedJniTimer jniTimer;
    return 0;
}

// Non-V CallFloatMethod (slot 55).  getSize() on a Font reports the size the
// guest asked for in Font.init(), and getWidthScale() the horizontal scale it
// asked for. The UI manager uses the port's unscaled display coordinates.
//
// getSize() USED TO ANSWER A CONSTANT 48 px.  The guest's own layout reads
// getSize() back, so it sized every label against a 48 px font while the port
// rasterised the text at the size the guest had asked for (140 px for the UI
// labels).  The text therefore came out far too large and collided with the
// label below it.
//
// getWidthScale() used to answer 0.f, which is the same bug wearing another
// hat: a zero horizontal scale is not a scale.
float jniCallFloatMethod(uintptr_t /*env*/, uintptr_t object,
                         uintptr_t methodId, ...) {
    ScopedJniTimer jniTimer;
    const JniMethodRecord* method = findJniMethod(methodId);
    const char* name = method != nullptr ? method->name : nullptr;
    FakeFont* font = asFontObject(object);
    if (font != nullptr) {
        if (rawEquals(name, "getSize")) {
            return font->size;
        }
        if (rawEquals(name, "getWidthScale")) {
            return font->widthScale;
        }
    }
    if (method != nullptr && !method->isStatic && rawEquals(name, "GetScreenScale") &&
        rawEquals(method->signature, "()F") &&
        rawEquals(className(method->clazz), "com/firemonkeys/cloudcellapi/UserInterfaceManager")) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set()) {
            guestViewWideLog("jni-ui-scale", 0, methodId, "GetScreenScale=1.0");
        }
        return 1.0f;
    }
    return 0.f;
}

float jniCallFloatMethodV(uintptr_t env, uintptr_t object,
                          uintptr_t methodId, void* /*args*/) {
    // The float getters supported here take no arguments.
    return jniCallFloatMethod(env, object, methodId);
}

// Defined further down, next to the static-void gate tracer; declared here so
// the scalar call paths below can use the same name filter and cap.
bool gateScalarNameInteresting(const char* name);
void gateTraceScalar(const char* kind, const char* name, long long result,
                     uintptr_t methodId);

// The ManagedMethod lookup helpers are defined further down, next to the void
// slot's dispatch. Declared here because the BOOLEAN slot needs them too, and
// that is the whole point of this change: FacebookWorker.GetSessionValid() and
// GooglePlayWorker.GetSessionValid() are boolean-returning, so they were
// answered by platformBoolForMethod's name table and never reached the
// registered stub -- which is why the guest kept saying "Social Media not
// initialised" no matter what the stub said.
const Class* managedClassFor(const char* classpath);
const ManagedMethod* managedMethodFor(const Class* clazz, const char* name);
const ManagedMethod* managedMethodByNameAlone(const char* name,
                                              const char** whichClass);

// Which JNI slot entered a call handler.
//
// Slots 61 (CallVoidMethod) and 62 (CallVoidMethodV) share one handler but
// pass DIFFERENT arg layouts: 62 hands over a `jobject*` array, while 61 hands
// over a `va_list*` (see the wrapper below). Indexing one as the other yields
// garbage that still looks like a pointer -- the same failure shape as the old
// baseOk probe, which manufactured confident zeros for six rounds. The entry
// site therefore rides on every Cloudcell line instead of being inferred.
//
// The boolean slots (37/38) join the same scheme, because the boolean
// dispatch added on 2026-10-19 has to know which layout it is holding too.
//
// thread_local, not a plain static: the guest drives this from several threads
// and a shared flag would stamp one thread's entry site onto another's line.
thread_local const char* t_jniVoidEntry = "62";

// Unpacks the guest's own variadic block. Defined further down, next to the
// block's layout; the boolean slot needs it too, because the guest's boolean
// helper (guest 0x10e8f2c) builds the same block.
static constexpr size_t kMaxGuestVarArgs = 16;

static size_t decodeGuestVarArgs(const void* block, const char* signature,
                                 jvalue* out, size_t maxOut);

// The Font's real metrics.
//
// Font.init() builds a Paint with the typeface at the requested size and reads
// Paint.getFontMetrics() off it (Font.java:72-89).  The guest's own layout
// reads those six numbers back, so they have to be the face's own numbers at
// the requested size -- the same face the paragraph is measured with.
//
// Before this, the port answered a 48 px set for EVERY font, and the guest
// therefore sized every label against a 48 px font while the port rasterised
// the text at the size the guest had asked for (140 px).  That mismatch is
// what made the Chinese labels come out far too large and collide with the
// label below them.
//
// A face that cannot be opened keeps the synthetic fallback, and the fact is
// logged rather than hidden.
void measureFontMetrics(FakeFont* font) {
    if (font == nullptr) {
        return;
    }
    font->measured = 0;
    glyphvector::FontMetrics metrics{};
    if (!glyphvector::fontMetricsFor(font->path, font->bold != 0, font->size,
                                     &metrics)) {
        static bool s_loggedNoMetrics = false;
        if (!s_loggedNoMetrics) {
            s_loggedNoMetrics = true;
            guestViewWideLog("jni-font-metrics", 0, 0,
                              "NO FACE METRICS: the face could not be opened; the "
                              "synthetic 48 px set is being used");
        }
        return;
    }
    font->ascent = metrics.ascent;
    font->descent = metrics.descent;
    font->height = metrics.height;
    font->top = metrics.top;
    font->bottom = metrics.bottom;
    font->leading = metrics.leading;
    font->measured = 1;
}

// Font.init(String path, boolean bold, boolean italic, float size, float
// widthScale) -- the only place the typeface and the text size come from.
//
// The port used to answer a synthetic 48 px for every Font object. That is
// harmless for the Font's own synthetic metrics, but GlyphVector reads
// getSize()/getWidthScale()/getTypeface() off the Font it is handed, so a
// synthetic size would lay every paragraph out at the wrong size.
void captureFontInit(FakeFont* font, const jvalue* argv, size_t argc, void* args,
                     bool guestBlock) {
    if (font == nullptr) {
        return;
    }
    if (argv != nullptr && argc >= 5) {
        font->size = argv[3].f;
        font->widthScale = argv[4].f;
        font->bold = argv[1].z != 0 ? 1u : 0u;
        font->italic = argv[2].z != 0 ? 1u : 0u;
        const char* path =
            jniStringValue(reinterpret_cast<uintptr_t>(argv[0].l));
        if (path != nullptr) {
            rawCopy(font->path, sizeof(font->path), path);
        }
        measureFontMetrics(font);
        return;
    }
    if (!guestBlock && args != nullptr) {
        // Slot 37 carries a real va_list. A float argument arrives promoted
        // to double, and a boolean promoted to int.
        va_list ap;
        va_copy(ap, *static_cast<va_list*>(args));
        const jstring pathArg = va_arg(ap, jstring);
        const jint boldArg = va_arg(ap, jint);
        const jint italicArg = va_arg(ap, jint);
        const double sizeArg = va_arg(ap, double);
        const double widthArg = va_arg(ap, double);
        va_end(ap);
        font->size = static_cast<float>(sizeArg);
        font->widthScale = static_cast<float>(widthArg);
        font->bold = boldArg != 0 ? 1u : 0u;
        font->italic = italicArg != 0 ? 1u : 0u;
        const char* path =
            jniStringValue(reinterpret_cast<uintptr_t>(pathArg));
        if (path != nullptr) {
            rawCopy(font->path, sizeof(font->path), path);
        }
        measureFontMetrics(font);
    }
}

int32_t jniCallBooleanMethodV(uintptr_t env, uintptr_t object,
                              uintptr_t methodId, void* args) {
    ScopedJniTimer jniTimer;
    const char* name = jniMethodName(methodId);
    jniTimer.set(classifyJniCall(name), name);
    // The guest's boolean helper (guest 0x10e8f2c) calls JNIEnv::
    // CallBooleanMethodV -- table slot 38 -- whose fourth argument is the
    // GUEST's own va_list block: the same 32-byte block the void slot
    // carries. Slot 37 (CallBooleanMethod, the non-V form) really does carry
    // a va_list*.
    //
    // t_jniVoidEntry tells the two apart: the non-V wrapper sets it to "37",
    // and slot 38 leaves it at the default "62". The old code read the "62"
    // case as a jvalue ARRAY, which handed the dispatcher the block's own
    // header words instead of the arguments -- and GlyphVector's
    // renderToTexture(int texId, int w, int h, float scale) is a boolean
    // method, so all four of its arguments arrived as garbage.
    const bool guestBlock = rawEquals(t_jniVoidEntry, "62");
    jvalue argv[kMaxGuestVarArgs];
    __builtin_memset(argv, 0, sizeof(argv));
    size_t argc = 0;
    if (args != nullptr && guestBlock) {
        const JniMethodRecord* argRec = findJniMethod(methodId);
        const char* argSig =
            argRec != nullptr && argRec->signature[0] != '\0' ? argRec->signature
                                                              : nullptr;
        argc = decodeGuestVarArgs(args, argSig, argv, kMaxGuestVarArgs);
    }
    // The response-header map: "hasNext" on the iterator the port handed
    // out. The name table below answers hasNext with false, which would end
    // the guest's header walk before the first entry.
    {
        bool headerResult = false;
        if (name != nullptr &&
            ccheaders::handleBoolean(object, name, &headerResult)) {
            ccHeaderTrace("hook-bool", name, "answered");
            return headerResult ? 1 : 0;
        }
        if (name != nullptr && rawEquals(name, "hasNext")) {
            char detail[96];
            __builtin_snprintf(detail, sizeof(detail), "obj=0x%llx",
                               (unsigned long long)object);
            ccHeaderTrace("hook-bool", name, detail);
        }
    }
    // Scoped by the receiver, not by the name. init / loadGlyph / loadBitmap /
    // loadBitmapDynamic are ordinary method names that other classes may also
    // declare, and platformBoolForMethod has no receiver to scope on (it is
    // shared with the static path, where there is no receiver at all). So the
    // name table below is left exactly as it was and only a Font receiver gets
    // the new answers. init returning false is what made the guest retry every
    // frame: Font.java bails out at :53 and :65 when the typeface is null, and
    // all three load* methods bail at :93, :114 and :150 on a null
    // defaultPaint, which only init() ever creates.
    FakeFont* font = asFontObject(object);
    if (font != nullptr && fontBoolMethod(name)) {
        if (rawEquals(name, "init")) {
            // The Java's init(String path, boolean bold, boolean italic,
            // float size, float widthScale) is where the typeface and the
            // text size come from. GlyphVector.initWithParagraph() asks the
            // Font it is handed for exactly these, so the real arguments
            // have to be captured instead of the synthetic 48 px.
            captureFontInit(font, argv, argc, args, guestBlock);
            font->initialised = 1;
            fontNoteInit(font);
            return 1;
        }
        else if (rawEquals(name, "loadGlyph")) {
            int32_t codePoint = 0;
            bool haveCodePoint = false;
            if (argv != nullptr && argc >= 1) {
                codePoint = argv[0].i;
                haveCodePoint = true;
            } else if (!guestBlock && args != nullptr) {
                va_list ap;
                va_copy(ap, *static_cast<va_list*>(args));
                codePoint = va_arg(ap, jint);
                va_end(ap);
                haveCodePoint = true;
            }
            if (haveCodePoint && codePoint >= 0) {
                glyphvector::SingleGlyphMetrics gm{};
                if (glyphvector::measureSingleGlyph(
                        font->path, font->bold != 0, font->size,
                        font->widthScale, static_cast<uint32_t>(codePoint), &gm)) {
                    font->glyphOffX = gm.offX;
                    font->glyphOffY = gm.offY;
                    font->glyphWidth = gm.width;
                    font->glyphHeight = gm.height;
                    font->glyphAdvance = gm.advance;
                    font->hasGlyphMetrics = 1;
                }
            }
            fontNoteGlyph(font);
            return 1;
        }
        else {
            // loadBitmap / loadBitmapDynamic(int codePoint, float offsetX,
            // float offsetY, float stroke, int outline) -> boolean.
            const bool isDynamic = rawEquals(name, "loadBitmapDynamic");
            int32_t codePoint = 0;
            float offsetX = 0.f;
            float offsetY = 0.f;
            float stroke = 0.f;
            int32_t outline = 0;
            bool haveArgs = false;
            if (argv != nullptr && argc >= 5) {
                codePoint = argv[0].i;
                offsetX = argv[1].f;
                offsetY = argv[2].f;
                stroke = argv[3].f;
                outline = argv[4].i;
                haveArgs = true;
            } else if (!guestBlock && args != nullptr) {
                va_list ap;
                va_copy(ap, *static_cast<va_list*>(args));
                codePoint = va_arg(ap, jint);
                offsetX = static_cast<float>(va_arg(ap, double));
                offsetY = static_cast<float>(va_arg(ap, double));
                stroke = static_cast<float>(va_arg(ap, double));
                outline = va_arg(ap, jint);
                va_end(ap);
                haveArgs = true;
            }
            bool rasterized = false;
            if (haveArgs && codePoint >= 0) {
                auto allocCallback = [](void* ctx, int32_t neededBytes) -> uint8_t* {
                    FakeFont* f = static_cast<FakeFont*>(ctx);
                    const uintptr_t handle = fontBmpDataForSize(f, neededBytes);
                    FakeByteArray* arr = asByteArray(handle);
                    return (arr != nullptr && arr->length >= neededBytes)
                               ? arr->data
                               : nullptr;
                };
                glyphvector::SingleGlyphBitmap bmp{};
                if (glyphvector::rasterizeSingleGlyph(
                        font->path, font->bold != 0, font->size,
                        font->widthScale, static_cast<uint32_t>(codePoint),
                        offsetX, offsetY, stroke, outline, isDynamic,
                        allocCallback, font, &bmp)) {
                    font->bmpLeft = bmp.left;
                    font->bmpTop = bmp.top;
                    font->bmpWidth = bmp.width;
                    font->bmpHeight = bmp.height;
                    font->bmpPitch = bmp.pitch;
                    font->hasBmpMetrics = 1;
                    rasterized = true;
                }
            }
            const uintptr_t bmpData = fontBmpData(font);
            if (!rasterized) {
                FakeByteArray* arr = asByteArray(bmpData);
                if (arr != nullptr && arr->length > 0) {
                    __builtin_memset(arr->data, 0, static_cast<size_t>(arr->length));
                }
                font->bmpLeft = 0;
                font->bmpTop = 0;
                font->bmpWidth = 0;
                font->bmpHeight = 0;
                font->bmpPitch = 0;
                font->hasBmpMetrics = 0;
            }
            if (!g_fontLoggedBitmap) {
                g_fontLoggedBitmap = true;
                const bool realBmp = font->hasBmpMetrics != 0;
                char details[192];
                __builtin_snprintf(
                    details, sizeof(details),
                    "%s -> true cp=U+%04X left=%d top=%d w=%d h=%d "
                    "pitch=%d real=%d",
                    isDynamic ? "loadBitmapDynamic" : "loadBitmap",
                    static_cast<unsigned>(codePoint),
                    realBmp ? font->bmpLeft : kFontBmpLeft,
                    realBmp ? font->bmpTop : kFontBmpTop,
                    realBmp ? font->bmpWidth : kFontBmpWidth,
                    realBmp ? font->bmpHeight : kFontBmpHeight,
                    realBmp ? font->bmpPitch : kFontBmpPitch,
                    rasterized ? 1 : 0);
                rawLog("[jni] Font ");
                rawLog(details);
                rawLog("\n");
            }
            fontNoteSummary(font, bmpData);
            return 1;
        }
    }
    if (name != nullptr && gateScalarNameInteresting(name)) {
        gateTraceScalar("gate-obj-bool", name, platformBoolForMethod(name), methodId);
    }

    // ManagedMethod dispatch, for the boolean slot.
    //
    // MEASURED 2026-10-19, archive 20261019-212333-loginok2. The guest's
    // Cloudcell object asks whether the social-media session is valid, and the
    // answer comes from FacebookWorker.GetSessionValid() /
    // GooglePlayWorker.GetSessionValid() -- both registered in cc_services.cpp
    // and both BOOLEAN-returning, so they went to this slot. This slot answered
    // from platformBoolForMethod's name table, which knows nothing of them, and
    // returned false. The guest then logged "Unable to send Sync, Social Media
    // not initialised." and spun its sync queue to 10765.
    //
    // Same interlock as the void slot: only a receiver this port allocated may
    // be dispatched to, because a managed method may write through it.
    if (name != nullptr) {
        const JniMethodRecord* rec = findJniMethod(methodId);
        const char* cls = rec != nullptr ? className(rec->clazz) : nullptr;
        const char* guessClass = nullptr;
        const ManagedMethod* method = nullptr;
        if (cls != nullptr) {
            const Class* clazz = managedClassFor(cls);
            method = managedMethodFor(clazz, name);
        }
        if (method == nullptr) {
            method = managedMethodByNameAlone(name, &guessClass);
        }
        if (method != nullptr && !method->takes_class) {
            const FakeObjectHeader* owned = fakeObjectHeaderFor(object);
            if (owned == nullptr) {
                if (rr3::gfxPerCallLog()) {
                    char why[224];
                    __builtin_snprintf(why, sizeof(why),
                                       "REFUSED %s.%s: receiver %p is not an object from "
                                       "this pool",
                                       method->clazz != nullptr &&
                                               method->clazz->classname
                                           ? method->clazz->classname
                                           : "?",
                                       name, (void *)object);
                    guestViewWideLog("cc-dispatch-bool",
                                     static_cast<unsigned long long>(methodId),
                                     static_cast<unsigned long long>(object), why);
                }
            } else {
                using Fn = jboolean (*)(JNIEnv*, jobject, jvalue*);
                jboolean result = 0;
                if (guestBlock && args != nullptr) {
                    // The guest's own variadic block, already unpacked above.
                    result = reinterpret_cast<Fn>(method->addr_array)(
                        reinterpret_cast<JNIEnv*>(env),
                        reinterpret_cast<jobject>(object),
                        argv);
                } else if (args != nullptr) {
                    using VFn = jboolean (*)(JNIEnv*, jobject, va_list);
                    va_list forwarded;
                    va_copy(forwarded, *static_cast<va_list*>(args));
                    result = reinterpret_cast<VFn>(method->addr_variadic)(
                        reinterpret_cast<JNIEnv*>(env),
                        reinterpret_cast<jobject>(object), forwarded);
                    va_end(forwarded);
                }
                if (rr3::gfxPerCallLog()) {
                    char detail[224];
                    __builtin_snprintf(detail, sizeof(detail),
                                       "class=%s method=%s -> %d",
                                       cls != nullptr
                                           ? cls
                                           : (guessClass != nullptr ? guessClass : "(none)"),
                                       name, (int)result);
                    guestViewWideLog("cc-dispatch-bool",
                                     static_cast<unsigned long long>(methodId),
                                     static_cast<unsigned long long>(object), detail);
                }
                return result ? 1 : 0;
            }
        }
    }
    if (name != nullptr) {
        if (rawEquals(name, "isAccelerometerAvailable")) {
            return rr3::switchPlatformSettings().gyroEnabled ? 1u : 0u;
        }
        if (rawEquals(name, "isKeyboardInputShown")) {
            return switchKeyboardActive() ? 1u : 0u;
        }
    }
    return platformBoolForMethod(name) ? 1u : 0u;
}

// Non-V CallBooleanMethod (slot 37). Guest C++ often calls the non-variadic
// form through a function pointer; wrap the V path.
int32_t jniCallBooleanMethod(uintptr_t env, uintptr_t object,
                             uintptr_t methodId, ...) {
    ScopedJniTimer jniTimer;
    va_list arguments;
    va_start(arguments, methodId);
    // Same entry-site marker as the void slot: slot 37 passes a va_list* and
    // slot 38 passes the guest's own variadic block, and the boolean dispatch
    // below has to know which one it is holding.
    //
    // Restored on the way out, like the void slot does: the marker is
    // thread_local state that a nested call on this thread could otherwise
    // inherit, and the boolean dispatch now branches on it.
    const char* previousEntry = t_jniVoidEntry;
    t_jniVoidEntry = "37";
    int32_t result = jniCallBooleanMethodV(env, object, methodId, &arguments);
    t_jniVoidEntry = previousEntry;
    va_end(arguments);
    return result;
}

int32_t jniCallIntMethodV(uintptr_t /*env*/, uintptr_t object,
                          uintptr_t methodId, void* /*args*/) {
    ScopedJniTimer jniTimer;
    const char* name = jniMethodName(methodId);
    // The response-header map: "size" on the value list. The name table
    // below has no "size", so the list would look empty and the guest would
    // never ask for the header value.
    {
        int32_t headerResult = 0;
        if (name != nullptr &&
            ccheaders::handleInt(object, name, &headerResult)) {
            ccHeaderTrace("hook-int", name, "answered");
            return headerResult;
        }
        if (name != nullptr && rawEquals(name, "size")) {
            char detail[96];
            __builtin_snprintf(detail, sizeof(detail), "obj=0x%llx",
                               (unsigned long long)object);
            ccHeaderTrace("hook-int", name, detail);
        }
    }
    const int32_t result = platformIntForMethod(name);
    if (name != nullptr && gateScalarNameInteresting(name)) {
        gateTraceScalar("gate-obj-int", name, result, methodId);
    }
    return result;
}

// Non-V CallIntMethod (slot 49). Same va_list wrap as CallObjectMethod.
int32_t jniCallIntMethod(uintptr_t env, uintptr_t object,
                         uintptr_t methodId, ...) {
    ScopedJniTimer jniTimer;
    va_list arguments;
    va_start(arguments, methodId);
    int32_t result = jniCallIntMethodV(env, object, methodId, &arguments);
    va_end(arguments);
    return result;
}

int32_t jniCallStaticIntMethodV(uintptr_t /*env*/, uintptr_t /*clazz*/,
                                uintptr_t methodId, void* /*args*/) {
    ScopedJniTimer jniTimer;
    const char* name = jniMethodName(methodId);
    const int32_t result = platformIntForMethod(name);
    if (name != nullptr && gateScalarNameInteresting(name)) {
        gateTraceScalar("gate-static-int", name, result, methodId);
    }
    return result;
}

// Non-V CallStaticIntMethod (slot 129). Wrap the V path.
int32_t jniCallStaticIntMethod(uintptr_t env, uintptr_t clazz,
                               uintptr_t methodId, ...) {
    ScopedJniTimer jniTimer;
    va_list arguments;
    va_start(arguments, methodId);
    int32_t result = jniCallStaticIntMethodV(env, clazz, methodId, &arguments);
    va_end(arguments);
    return result;
}

// ---- gate instrumentation (observation only; no behaviour change) ----------
//
// The freeze sits immediately after the JNI sequence that ends at getAppPath,
// and the question under test is whether the guest reached a Platform alert /
// download-consent gate that this faked layer can never answer. Three of the
// JNI slots that carry that traffic had no logging at all, so "showMessage was
// not called" was unfalsifiable:
//
//   jniCallStaticVoidMethodV    - Platform.showMessage / exitApp / openURL
//   jniCallStaticBooleanMethodV - isNetworkAvailable / isMobileDataAvailable
//                                 / isNetworkSettingsShown
//   jniCallStaticIntMethodV      - state getters behind the same gate
//
// Each is now logged with the guest return address, so a call that happens can
// be tied to a rr3+offset and compared against the string table offline.
// showMessage additionally gets its whole argument tuple: the five label
// strings and the three callback ids that ndPlatformJNI::addAlertMessage hands
// out from a global counter. The id is what a real UI thread would feed back
// into MainActivity.alertMessageExecuteCallback, so it is the only part that
// could ever unblock the guest.
//
// Bounded: the counters below cap the log so a spin inside these paths cannot
// flood the SD card.
constexpr unsigned kGateMaxLines = 24;
unsigned g_gateStaticVoidLines = 0;
unsigned g_gateStaticScalarLines = 0;
unsigned g_gateShowMessageLines = 0;

// Name filter for the scalar slots. These are called in tight init loops, so
// only the ones that can carry a gate are worth a line each.
bool gateScalarNameInteresting(const char* name) {
    return rawEquals(name, "isNetworkAvailable") ||
           rawEquals(name, "isMobileDataAvailable") ||
           rawEquals(name, "isNetworkSettingsShown") ||
           rawEquals(name, "isDataAvailable") ||
           rawEquals(name, "hasConsent") ||
           rawEquals(name, "getDownloadConsentState") ||
           rawEquals(name, "isLegalUsageEnabled") ||
           rawEquals(name, "getConsentStatus");
}

// One line for a scalar call the engine uses to probe the gate. The answer is
// printed next to the name because the answer IS the interesting part: every
// value here comes from platformBoolForMethod/platformIntForMethod, so a
// "false" that was hard-coded rather than measured shows up directly.
void gateTraceScalar(const char* kind, const char* name, long long result,
                     uintptr_t methodId) {
    if (g_gateStaticScalarLines >= kGateMaxLines) {
        return;
    }
    ++g_gateStaticScalarLines;
    const uintptr_t bias = resolveMainImageLoadBias();
    const uintptr_t ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    char details[192];
    __builtin_snprintf(details, sizeof(details), "method=%s -> %lld ra=rr3+%llx", name,
                       result, (unsigned long long)(ra > bias ? ra - bias : ra));
    guestViewWideLog(kind, static_cast<unsigned long long>(methodId),
                     (unsigned long long)ra, details);
}

// Platform.showMessage(title, body, positive, negative, neutral,
//                      idPositive, idNegative, idNeutral)V
//
// Returns the parsed call so the caller can answer the dialog. The va_arg walk
// happens before the log-budget check and exactly once, for two reasons: the
// enqueue below needs the same three ids, and a second walk over the same
// va_list would run off the end of it; and the answer must not be gated by the
// log budget - the trace is best-effort, the answer is not.
//
// The three ids are 64-bit. Platform.showMessage declares them `long`
// (Platform.java:1423: `..., long j, long j2, long j3`), so each one arrives in
// its own 8-byte AArch64 variadic slot. va_arg(*vap, int) read 4 bytes of an
// 8-byte argument and dropped the high half; the ids seen so far
// (120977816, 131320216) are small enough that the truncation looked correct
// by accident. The slot advance is 8 either way, so widening the read changes
// no offsets - it only stops discarding half the value.
struct ShowMessageCall {
    const char* title = "";
    const char* body = "";
    const char* positive = "";
    const char* negative = "";
    const char* neutral = "";
    int64_t idPositive = 0;
    int64_t idNegative = 0;
    int64_t idNeutral = 0;
    bool parsed = false; // false when args was null: nothing to read, nothing to answer
};

ShowMessageCall gateTraceShowMessage(void* args) {
    ShowMessageCall call{};
    if (args == nullptr) {
        return call;
    }
    va_list* vap = reinterpret_cast<va_list*>(args);
    const uintptr_t h[5] = {
        va_arg(*vap, uintptr_t), va_arg(*vap, uintptr_t), va_arg(*vap, uintptr_t),
        va_arg(*vap, uintptr_t), va_arg(*vap, uintptr_t),
    };
    call.title = jniStringValue(h[0]);
    call.body = jniStringValue(h[1]);
    call.positive = jniStringValue(h[2]);
    call.negative = jniStringValue(h[3]);
    call.neutral = jniStringValue(h[4]);
    call.idPositive = va_arg(*vap, int64_t);
    call.idNegative = va_arg(*vap, int64_t);
    call.idNeutral = va_arg(*vap, int64_t);
    call.parsed = true;

    if (g_gateShowMessageLines < kGateMaxLines) {
        ++g_gateShowMessageLines;
        char details[512];
        // %lld on all four: the ids are int64_t now, and a %d here would
        // truncate the very value this line exists to show.
        __builtin_snprintf(
            details, sizeof(details),
            "title='%.48s' body='%.48s' pos='%.48s' neg='%.48s' neutral='%.48s'"
            " ids=%lld/%lld/%lld"
            " -> enqueue alertMessageExecuteCallback(%lld)",
            call.title, call.body, call.positive, call.negative, call.neutral,
            static_cast<long long>(call.idPositive),
            static_cast<long long>(call.idNegative),
            static_cast<long long>(call.idNeutral),
            static_cast<long long>(call.idPositive));
        if (rr3::gfxPerCallLog()) {
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "gate-show-message", static_cast<unsigned long long>(call.idPositive),
                                static_cast<unsigned long long>(call.idNegative), details);
        }
    }
    return call;
}

// ---------------------------------------------------------------------------
// Answering the dialog on the path the guest actually uses.
//
// The gate trace above used to be the whole of the handling, which left the
// fatal modal unanswered:
//
//   phase=gate-show-message ordinal=131320216 title='不可恢复的错误'
//     body='加载游戏数据时出错，请重新启动《真实赛车3》。' ids=131320216/0/0
//
// Only the positive button exists, and alertMessageExecuteCallback is the only
// thing that clears the state it is blocking on, so the run had no way out.
// rr3_Platform.cpp:73 already does the right thing - trace, defer, resolve the
// export, answer positive - but the guest never reaches that class table: it
// calls through the JNIEnv vtable implemented in this file. The proof is in
// the log rather than inferred: all five cloudcell_pump: lines of the failing
// run read enqueued_total=0, and platform_show_message is the only enqueuer on
// that dialog's path.
//
// Only the positive id is ever fired. MainActivity.java:205 maps the negative
// button to Platform.exitApp(), so firing it would quit the game - and the
// guest is passing idNegative=0 here, i.e. there is no second button anyway.
//
// Deferred rather than inline, exactly as cloudcell_defer.h requires:
// answering inside showMessage would run the guest's button handler while a
// Cloudcell manager mutex is held and an HttpRequest worker is still
// half-constructed. (A function-local static is the one lock this path can
// touch, and it is taken by whichever host thread drains the queue first -
// never by a guest thread.)
// ---------------------------------------------------------------------------

// Java: public native void alertMessageExecuteCallback(long j) on MainActivity
// (MainActivity.java:156), so the JNI signature is (J)V and the third argument
// arrives as a full 64-bit register. Measured rather than assumed: the export
// at 0x12b3c50 is
//
//     adrp/ldr x8, [..] ; cbz x8, ret
//     adrp/ldr x8, [..] ; mov x1, x2 ; ldr x0, [x8] ; b 0x12b8ed4
//
// `mov x1, x2` is an X-register move - the whole third register, with no w-form
// and no narrowing - and its tail target 0x12b8ed4 is the `cbz x1 ; br x1`
// dispatch thunk, so all 64 bits travel on. Reading the argument as a jint
// dropped the high half; with the ids seen so far (120977816, 131320216) that
// went unnoticed, which is exactly why it has to be fixed rather than watched.
// env/thiz are passed properly anyway.
//
// jlong rather than int64_t to match the JNI-signature spelling used by the
// other shims (rr3_Platform.cpp:188); jni.h:36 defines it as int64_t.
using AlertExecuteFn = void (*)(JNIEnv*, jobject, jlong);

// The real export name, and the single place it is resolved.
//
// The name is the guest's own, not a reconstruction: the exact string
// "Java_com_firemint_realracing_MainActivity_alertMessageExecuteCallback"
// occupies 0x8bc2..0x8c06 of libRealRacing3.so - it is the name the guest uses
// to register its own natives, and the image carries no other spelling of it.
// The previous spelling here and in rr3_Platform.cpp carried a spurious
// "3", so this resolved NULL on every run and the alert-answering path had
// never executed - the dialog was raised and nothing ever answered it.
//
// One helper, memoised, shared by the deferred callback below and by
// alertCallbackExportSelfTest, so a green self-test is a statement about the
// exact pointer the callback will call rather than about a parallel lookup.
AlertExecuteFn alertExecuteCallback() {
    static AlertExecuteFn fn = cloudcell_native<AlertExecuteFn>(
        "Java_com_firemint_realracing_MainActivity_alertMessageExecuteCallback");
    return fn;
}

// One-shot startup self-test for the export above.
//
// A wrong name here fails silently by nature: dlsym returns NULL, nothing
// crashes, and the only symptom is a dialog that is raised and never answered -
// the AssetDownloadService freeze documented in rr3_Platform.cpp's header, which
// shows up much later as a stall with no proximate cause. One line at startup
// turns that into a boot-time answer.
//
// Runs from runGuestJniOnLoad, the first guest-facing entry point, after the
// loader has mapped the guest images. Guarded so the whole run costs one
// lookup, and it uses rawLog (a bare svcOutputDebugString) so it stays clear of
// the guest TLS scope the JNI entry points run under.
void alertCallbackExportSelfTest() {
    static bool sDone = false;
    if (sDone) {
        return;
    }
    sDone = true;
    if (alertExecuteCallback() != nullptr) {
        rawLog("alert-callback-selftest: OK resolved "
               "Java_com_firemint_realracing_MainActivity_alertMessageExecuteCallback "
               "sig=(J)V\n");
    } else {
        rawLog("alert-callback-selftest: FAIL could not resolve "
               "Java_com_firemint_realracing_MainActivity_alertMessageExecuteCallback "
               "- every alert will stay unanswered\n");
    }
}

// One-shot startup census of the whole Cloudcell callback layer.
//
// alertCallbackExportSelfTest above answers for one symbol. This one answers for
// the layer: every distinct name cloudcell_native<>() is ever asked to resolve,
// counted against the main image. The lookup this replaced resolved against the
// host table and so returned 0 for all of them, silently - a NULL callback skips
// the invocation and reports nothing, so an entire callback layer could be dead
// for the life of the port and the only symptom would be a feature that never
// answers. One number at boot is the difference between that and a fact.
//
// Costs one pass over a fixed list at startup and nothing after. The list lives
// next to the lookup in cloudcell_natives.h so it cannot drift away from the
// call sites. It calls rr3::resolveMainImageExport directly rather than going
// through cloudcell_native<>, so the line measures the symbol table and not some
// wrapper over it. rawLog, as above, to stay clear of the guest TLS scope.
//
// Adds no mutex and no fsync: one bool, one fixed-size buffer, one pass.
void cloudcellNativesResolveSelfTest() {
    static bool sDone = false;
    if (sDone) {
        return;
    }
    sDone = true;
    unsigned count = 0;
    const char *const *names = cloudcellNativeNames(count);
    unsigned resolved = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (rr3::resolveMainImageExport(names[i]) != 0) {
            ++resolved;
        } else {
            // Named individually: a bare "20/25" says the layer is broken but not
            // which callbacks, and the whole failure class here is a name that
            // looks right and is not.
            char line[192];
            __builtin_snprintf(line, sizeof(line),
                               "cloudcell-natives: MISSING %s\n", names[i]);
            rawLog(line);
        }
    }
    char line[96];
    __builtin_snprintf(line, sizeof(line),
                       "cloudcell-natives: %u/%u resolved in the main image\n",
                       resolved, count);
    rawLog(line);
}

// 80 ms: fast enough that the guest's next AssetDownloadService poll sees the
// answer, slow enough that a permanently empty queue costs ~12 wakeups a
// second and nothing else.
constexpr int64_t kAlertPumpIntervalNanos = 80000000;

// 0xEA01: the value libnx's condvarWaitTimeout documents for a wait that expired
// on its own (switch/kernel/condvar.h: "@return Result code (0xEA01 on
// timeout)"). Named so the anomaly test at the wait site reads as the thing it
// is rather than as a magic number, and so a libnx change is one edit here. 0
// means success, i.e. condvarWake actually signalled this thread.
constexpr uint32_t kCondvarWaitTimeoutResult = 0xEA01;

// 256 KiB (matching kHostMinimumStackSize in pthread_bridge.cpp).
// Historically left at 0x4000 (16 KiB) during an early condvar investigation,
// which overflowed on real hardware when a post-race Cloudcell callback ran
// guestMkdir -> resolvePath -> resolvePathImpl (total ~16.8 KiB > 16 KiB,
// faulting on `stp x29, x30, [sp]` below the stack bottom). Because this
// worker installs GuestTlsScope and executes arbitrary deferred guest
// callbacks via cloudcell_pump(), it must have full guest-grade stack headroom.
constexpr uint32_t kAlertPumpStackSize = 0x40000;

// 0x3B, not the 0x2C this thread used to be created at. libnx's own header
// (switch/kernel/thread.h:37) says 0x3B "is a special priority on cores 0..2
// that enables preemptive multithreading"; 0x2C is only "the usual priority of
// the main thread" and is NOT time-sliced. A long-lived 0x2C thread that is not
// sleeping holds its core and same-or-lower-priority threads wait even while
// the other three cores sit idle. This pump sleeps 80 ms between ticks, so the
// window is narrow, but it is 12 times a second for the life of the process.
// Guest threads are unaffected: libnx's __syscall_thread_create hardcodes
// w5 = 0x3b, so every pthread_create already gets the preemptive priority.
// Deliberately NOT logged: the point of the change is to perturb scheduling as
// little as possible, and a tick that logs 12x/second is itself a scheduler
// cost. Grep kDiagnosticThreadPriority to find the sites.
constexpr int kDiagnosticThreadPriority = 0x3B;

std::atomic<bool> g_alertPumpRunning{false};
std::atomic<bool> g_alertPumpStarted{false};
Thread g_alertPumpThread;

// The 80 ms tick's wait, swapped from svcSleepThread to the pair the detached
// reaper already blocks on (pthread_bridge.cpp:3989, condvarWaitTimeout on
// gThreadsChanged). Same reason, same primitive, so there is nothing new to
// trust: in the 20261004-030501-pump-before run this thread logged
// "alert-pump: started" and never produced a second tick, because
// svcSleepThread on an Eden-created thread does not come back. The condvar
// route is the in-tree precedent, not a new mechanism.
//
// libnx Mutex + CondVar, NOT std::mutex. This thread is host-only -- it is
// created by threadCreate at jni_bridge.cpp:2045 and never runs on a guest call
// path -- so the "no std::mutex on a guest-visible path" rule is not engaged,
// and naming the type here is what keeps that true if this code is moved later.
Mutex g_alertPumpWaitLock{};
CondVar g_alertPumpWait{};

// One-shot, second iteration only, behind the same one-shot pattern the rest of
// this file uses (cloudcellNativesResolveSelfTest's `static bool sDone`). It
// answers one question -- did the wait actually expire and wake this thread a
// second time -- and an interval far from kAlertPumpIntervalNanos means the
// wait returned early or immediately, which is the failure the whole change is
// guarding against.
std::atomic<bool> g_alertPumpWakeReported{false};

// One-shot, FIRST statement of the thread body. file-scope std::atomic plus
// exchange(), deliberately NOT a function-local `static bool` with a non-trivial
// initialiser: that form is guarded by __cxa_guard_acquire, which takes a lock
// on first use, and this flag's whole job is to report that the thread reached
// its first statement at all. A guard would put a lock acquisition in front of
// the first observable statement of a thread that is already suspected of never
// reaching it. g_alertPumpWakeReported above is the same shape for the same
// reason.
std::atomic<bool> g_alertPumpEntryReported{false};

// One-shot, first completed wait, immediately before the drain. NOT a duplicate
// of g_alertPumpWakeReported, which is ticks == 2 and measures the wait: this
// one is ticks == 1, and it exists because reading the body shows the only thing
// between the first wait and the first pump output is cloudcell_pump's own
// std::mutex. Without it, "the first-statement line printed but wake-wakeup did
// not" is still ambiguous between a block before the wait and a block inside
// the drain.
std::atomic<bool> g_alertPumpDrainReported{false};

// One-shot, first iteration, between ++ticks and the first mutexLock. The two
// lines above bracket the wait slice from the outside, but neither sits on its
// near side, so "entered the loop body" and "got as far as the lock" are still
// a single event. This is that boundary, and it is the only line the next run
// needs: thread-body-enter, pre-lock and reached-drain together pin the block
// to one of three single statements. Same file-scope std::atomic shape as the
// other two, for the reason given at g_alertPumpEntryReported.
std::atomic<bool> g_alertPumpPreLockReported{false};

// Two bounded emits of condvarWaitTimeout's Result, which the call at the wait
// site used to discard. Both are file-scope std::atomic<bool> for the reason
// given at g_alertPumpEntryReported, and both are one-shot, so the process can
// print at most two of these lines no matter how long it runs.
//
// Deliberately two flags and not one. 0xEA01 is the expected, normal result, so
// a single first-result-only line would report 0xEA01 forever and never notice
// a later tick degrading -- and "times out correctly and then stops" is exactly
// the shape one first-result line cannot tell apart from health. Two flags make
// the next run able to distinguish it.
std::atomic<bool> g_alertPumpWaitRcReported{false};
std::atomic<bool> g_alertPumpWaitRcAnomalyReported{false};

void alertPumpWorker(void* opaque) {
    // Declared ahead of the one-shot below because that one-shot fills it in.
    // The initialiser is a constant, so it costs nothing and cannot block.
    uint64_t bootMs = 0;
    // ---- FIRST STATEMENT OF THE BODY, BEFORE ANYTHING ELSE ----------------
    //
    // Everything ahead of this line in the entry path is libnx's own thread
    // trampoline (__libnx_initthread and whatever newlib work it does), which is
    // outside this file and outside this log. That is exactly why this line is
    // needed: it is the only thing that can separate the two failures that look
    // identical from the parent's side. "alert-pump: started" is written by the
    // PARENT at startAlertPump, after threadStart returns, and proves nothing
    // about the child. So -- this line absent means the child never ran its
    // first statement (the block is in the trampoline, or the child never got
    // scheduled); this line present with no wake-wakeup means the child ran and
    // blocked in this body.
    //
    // rawLog, not trace/appendGuestBootLine, so it lands in Eden's debug output
    // alongside alert-pump: started and alert-pump: wake-wakeup -- the sink the
    // two of those already use. rawLog is a bare svcOutputDebugString
    // (jni_bridge.cpp:478) with no TLS, no allocation and no file handle, which
    // is what makes it safe on a raw threadCreate thread whose TLS was installed
    // by libnx rather than by us. samplerWorker reaching appendGuestBootLine
    // (fopen/fprintf/fclose) on a raw thread is the proof that this is safe here.
    //
    // boot_ms is the reaper's convention, censusMillis (pthread_bridge.cpp:472):
    // cntpct_el0 * 1000 / armGetSystemTickFreq. cntpct_el0 is zeroed at boot, so
    // this is ms since boot. The guest-view log carries no timestamps at all, so
    // without this the entry cannot be compared against alert-pump: started or
    // against the reaper's 1 s cadence.
    if (!g_alertPumpEntryReported.exchange(true)) {
        const uint64_t entryFreq = armGetSystemTickFreq();
        bootMs = armGetSystemTick() * 1000ULL / (entryFreq != 0 ? entryFreq : 1);
        char enter[192];
        __builtin_snprintf(enter, sizeof(enter),
                           "alert-pump: thread-body-enter handle=0x%x"
                           " boot_ms=%llu site=first-statement",
                           (unsigned)threadGetCurHandle(),
                           (unsigned long long)bootMs);
        rawLog(enter);
    }
    (void)opaque;
    // cntpct_el0 ticks, not nanoseconds: armGetSystemTick is a register read
    // (libnx include/switch/arm/counter.h), scaled by armGetSystemTickFreq below.
    const uint64_t firstTick = armGetSystemTick();
    unsigned long long ticks = 0;
    bool tlsReturnReported = false;
    bool tlsFailureReported = false;
    const auto readThreadPointer = []() {
        uintptr_t pointer{};
        __asm__ volatile("mrs %0, tpidr_el0" : "=r"(pointer));
        return pointer;
    };
    while (g_alertPumpRunning.load(std::memory_order_relaxed)) {
        ++ticks;
        // One-shot, first iteration, immediately before the first mutexLock.
        // Reading table for the next run (alert-pump: pre-lock):
        //   absent, with thread-body-enter present => the block is between the
        //     entry log and this line -- armGetSystemTick, the relaxed load,
        //     ++ticks, or the log call itself -- or the thread faulted before
        //     reaching it, because a faulted thread reports nothing at all.
        //     That is the shape a 16 KB stack running out would take.
        //   present, reached-drain absent => the block is the wait slice: the
        //     mutexLock, the condvarWaitTimeout or the mutexUnlock below. It
        //     cannot be a contended lock: g_alertPumpWaitLock is named in
        //     exactly two places in this file, the lock and the unlock
        //     enclosing this one, and nothing anywhere signals
        //     g_alertPumpWait, so on tick 1 the mutex is uncontended by
        //     construction and condvarWaitTimeout is the only blocking call
        //     left in the window.
        //   present, reached-drain present => the wait returned and the block
        //     is inside cloudcell_pump.
        //
        // running=1 is free here and closes the one shape that mimics this
        // failure exactly: g_alertPumpRunning false makes the while below
        // never be taken, and the body then falls off its end having armed
        // neither reached-drain nor wake-wakeup. It is stored true at
        // startAlertPump before threadCreate and cleared only on the
        // create-failure path, so it must read 1 -- this line is what makes
        // that measured rather than argued.
        //
        // sp is the frame address at the top of the loop body, so it pins the
        // body's own stack depth: a value within a few hundred bytes of the
        // top of a 0x4000 allocation says the body is shallow and the 16 KB
        // stack is not under pressure at this point, which is the half of the
        // stack hypothesis this placement can answer without touching the
        // stack size. stack is the value actually passed to threadCreate,
        // logged here rather than changed.
        if (ticks == 1 && !g_alertPumpPreLockReported.exchange(true)) {
            char pre[176];
            __builtin_snprintf(pre, sizeof(pre),
                               "alert-pump: pre-lock iters=%llu running=%d"
                               " sp=0x%llx stack=0x%llx site=pre-mutexLock",
                               ticks,
                               (int)g_alertPumpRunning.load(
                                   std::memory_order_relaxed),
                               (unsigned long long)(uintptr_t)
                                   __builtin_frame_address(0),
                               (unsigned long long)kAlertPumpStackSize);
            rawLog(pre);
        }
        // A/B, 2026-10-04. DEFAULT IS SLEEP, NOT CONDVAR-WAIT.
        //
        // NOT a fix, and the reason matters. A first version of this comment
        // claimed the 80 ms timeout simply never expires on Eden. The sampler in
        // guest_view_probe.cpp falsifies that directly: it uses the identical
        // primitive and logged "sampler-wake iters=2 interval_ns=150907708"
        // against a 75 ms target, in a run from BEFORE this change. The real
        // finding is that the wait is UNRELIABLE, not dead: this thread, on
        // byte-identical code, went wait-result 0 -> 1 between two consecutive
        // runs (20261004-075251 vs 20261004-075549). A wait that fires
        // sometimes is worse for diagnosis than one that never fires, because
        // the run that happens to work reads as a fix.
        //
        // The switch stays, and not as a fix. g_alertPumpWait has no signaler
        // anywhere and g_alertPumpWaitLock is named only at the lock and the
        // unlock around this call, so there is no producer, no shared invariant
        // and no contended region. It was a sleep wearing a lock, which is
        // exactly what svcSleepThread says. The sampler's tick got the same
        // treatment, so one grep compares the two.
        //
        // What this thread actually does next is the open question, and it is
        // not a wait: in 20261004-075549 it produced wait-result=1 and then
        // reached-drain=0, which puts the block inside cloudcell_pump's lock
        // on g_queue_lock -- held by the guest's main thread while it spins
        // inside the render call.
        //
        // CORRECTED 2026-10-16: this said "std::lock_guard<std::mutex>", which
        // is wrong. cloudcell_defer.cpp:64 is `static Mutex g_queue_lock{}` --
        // a libnx Mutex, try-locked at cloudcell_defer.cpp:236. Naming it a
        // std::mutex invites the next reader to "port" the fix onto a Mutex
        // that already is one. The measurement underneath is unaffected, and it
        // is also why ccmode=bg cannot work: see
        // docs/compose/spec/unblock-menu-loading.md S4.
#ifndef RR3_ALERT_PUMP_CONDVAR
#define RR3_ALERT_PUMP_CONDVAR 0
#endif
        Result waitRc = kCondvarWaitTimeoutResult;
        if (RR3_ALERT_PUMP_CONDVAR) {
            mutexLock(&g_alertPumpWaitLock);
            waitRc = condvarWaitTimeout(
                &g_alertPumpWait, &g_alertPumpWaitLock,
                static_cast<s64>(kAlertPumpIntervalNanos));
            mutexUnlock(&g_alertPumpWaitLock);
        } else {
            svcSleepThread(static_cast<s64>(kAlertPumpIntervalNanos));
        }
        // Bounded to two lines per process: the first Result this thread ever
        // gets back, then the first Result that is not the expected timeout.
        // Both flags are consumed even when only one line prints, so the
        // combined case (an unexpected Result on the very first wait) stays one
        // line and the reader sees the anomaly on the first-wait-return line
        // rather than getting a near-duplicate.
        const bool firstWaitRc = !g_alertPumpWaitRcReported.exchange(true);
        const bool firstAnomaly =
            RR3_ALERT_PUMP_CONDVAR &&
            waitRc != kCondvarWaitTimeoutResult &&
            !g_alertPumpWaitRcAnomalyReported.exchange(true);
        if (firstWaitRc || firstAnomaly) {
            // censusMillis' formula (pthread_bridge.cpp:472),
            // cntpct_el0*1000/freq, recomputed live rather than reusing the
            // entry stamp `bootMs` holds: the anomaly emit can land on any
            // later tick, and the entry stamp would then report when the thread
            // started rather than when the anomaly happened. armGetSystemTick is
            // a register read, same as the firstTick above.
            const uint64_t rcFreq = armGetSystemTickFreq();
            const uint64_t rcBootMs =
                armGetSystemTick() * 1000ULL / (rcFreq != 0 ? rcFreq : 1);
            char wrc[192];
            __builtin_snprintf(wrc, sizeof(wrc),
                               "alert-pump: wait-result rc=0x%08x iters=%llu"
                               " slice_ns=%lld boot_ms=%llu site=%s",
                               (unsigned)waitRc, ticks,
                               (long long)kAlertPumpIntervalNanos,
                               (unsigned long long)rcBootMs,
                               firstWaitRc ? "first-wait-return"
                                           : "first-non-timeout");
            rawLog(wrc);
        }
        if (ticks == 2 && !g_alertPumpWakeReported.exchange(true)) {
            const uint64_t freq = armGetSystemTickFreq();
            const uint64_t intervalNs =
                (armGetSystemTick() - firstTick) * 1000000000ULL /
                (freq != 0 ? freq : 1);
            char wake[160];
            __builtin_snprintf(wake, sizeof(wake),
                               "alert-pump: wake-wakeup iters=%llu"
                               " interval_ns=%llu target_ns=%lld"
                               " prim=condvarWaitTimeout",
                               ticks, (unsigned long long)intervalNs,
                               (long long)kAlertPumpIntervalNanos);
            rawLog(wake);
        }
        // One-shot, first completed wait, immediately before the drain. Reaching
        // here at all means the wait returned (so the wait slice and the condvar
        // are both fine) and the tick is about to enter cloudcell_pump, whose
        // first act is std::lock_guard<std::mutex> on g_queue_lock
        // (cloudcell_defer.cpp:71) -- the only lock on this thread's tick-1 path
        // that anybody else can hold, and the only newlib-backed state the body
        // touches. So this line splits the remaining question cleanly:
        //   present + no wake-wakeup => the block is inside cloudcell_pump
        //   absent                 => the block is the wait itself, or the
        //                             mutexLock/mutexUnlock pair above it
        // Both are one-shot, and both are rawLog, so together with the
        // first-statement line the next run needs at most three new lines in
        // Eden's log to place the block exactly.
        if (ticks == 1 && !g_alertPumpDrainReported.exchange(true)) {
            char reach[160];
            __builtin_snprintf(reach, sizeof(reach),
                               "alert-pump: reached-drain iters=%llu"
                               " boot_ms=%llu site=pre-cloudcell_pump",
                               ticks, (unsigned long long)bootMs);
            rawLog(reach);
        }
        // always_log=false, and it matters: this tick runs ~12 times a second
        // for the life of the process and the queue is empty on almost all of
        // them, so the always-logging form would bury everything else (the
        // reason cloudcell_defer.h gives for the per-frame site). With false
        // the pump line appears only when there was something to drain, and
        // that line is what makes the answer attributable.
        // This worker is a raw libnx thread. Deferred guest callbacks can read
        // the Android stack canary at TPIDR_EL0 + 0x28 on entry.
        const uintptr_t hostTls = tlsReturnReported ? 0 : readThreadPointer();
        bool pumpReturned = false;
        {
            GuestTlsScope guestTls;
            if (guestTls.active()) {
                cloudcell_pump("alert-pump", false);
                pumpReturned = true;
            }
        }
        if (pumpReturned && !tlsReturnReported) {
            const bool restored = readThreadPointer() == hostTls;
            guestViewWideLog("alert-pump-tls", ticks, 0, restored
                ? "active=1 pump_returned=1 restored=1"
                : "active=1 pump_returned=1 restored=0");
            tlsReturnReported = true;
        } else if (!pumpReturned && !tlsFailureReported) {
            guestViewWideLog("alert-pump-tls", ticks, 0, "active=0 pump_skipped=1");
            tlsFailureReported = true;
        }
    }
}

// Start the drain thread, exactly once.
//
// Started from here rather than from the Cloudcell init, because of the shape
// of this particular failure: the guest's view UI had already exited by the
// time the dialog was raised, so a thread tied to the view or frame-loop
// lifetime would already be gone. One that starts with the first alert cannot
// be too late.
//
// A raw libnx thread, matching startGuestPcSampler(). Not the guest pthread
// bridge, which guest_view_probe.cpp:147 records as never leaving
// svcSleepThread on Eden. samplerWorker is the precedent that logging is safe
// from here: it is also a threadCreate thread and it calls appendGuestBootLine
// (guest_view_probe.cpp:424), which works because newlib reaches its thread
// vars via TPIDRRO_EL0 and not the guest block in TPIDR_EL0. The sleep between
// ticks is load-bearing, not laziness: an instrument in this file that spun
// without one produced no output at all, having starved everything else (see
// the note at guest_view_probe.cpp:465).
//
// Adds no std::mutex and no fsync. The only new shared state is the atomic run
// flag; cloudcell_pump's own lock is taken and dropped inside
// cloudcell_defer.cpp:50-68 before any callback runs, which is what makes
// calling it from this second thread safe.
void startAlertPump() {
    bool expected = false;
    if (!g_alertPumpStarted.compare_exchange_strong(expected, true)) {
        return;
    }
    g_alertPumpRunning.store(true, std::memory_order_relaxed);
    s32 alertCore = -2;
    u64 allowedMask = 0;
    if (R_SUCCEEDED(svcGetInfo(&allowedMask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) {
        if ((allowedMask & (1ULL << 2)) != 0) alertCore = 2;
        else if ((allowedMask & (1ULL << 1)) != 0) alertCore = 1;
    }
    if (R_FAILED(threadCreate(&g_alertPumpThread, alertPumpWorker, nullptr,
                              nullptr, kAlertPumpStackSize,
                              kDiagnosticThreadPriority,
                              alertCore))) {
        g_alertPumpRunning.store(false, std::memory_order_relaxed);
        g_alertPumpStarted.store(false, std::memory_order_relaxed);
        rawLog("alert-pump: threadCreate failed; queued alerts have no drain\n");
        return;
    }
    const u64 secondaryAppMask = allowedMask & 0x6ULL;
    if (alertCore >= 0 && secondaryAppMask != 0) {
        svcSetThreadCoreMask(g_alertPumpThread.handle, alertCore, static_cast<u32>(secondaryAppMask));
    }
    // Never joined, on the census reporter's reasoning (pthread_bridge.cpp:2361):
    // the handoff must not block on a diagnostic thread. The process exit
    // reclaims it, and there is no teardown path this file owns to stop it on
    // - the only one that exists, stopGuestPcSampler(), is reached when the
    // frame loop ends, which is before the alert that needs this thread.
    threadStart(&g_alertPumpThread);
    rawLog("alert-pump: started\n");
}

// The one place an alert is answered, shared by both routes that reach this
// export: the static-void gate below (jniCallStaticVoidMethodV) and
// rr3_Platform.cpp's platform_show_message. They used to carry a duplicated
// lookup and a duplicated deferred body, which is how the two drifted apart
// last time; the resolution and the answer now live here only.
//
// guestX1 is whatever the guest actually put in x1 on the route that got us
// here, kept purely so the one log line below can report it. It is NOT used as
// thiz, for the reason given at the call site.
void alertAnswerPositiveImpl(uintptr_t env, int64_t idPositive,
                             uintptr_t guestX1) {
    // Consumer before producer: if the thread cannot be created the enqueue
    // below still happens, and this rawLog line is what says nobody will take
    // it. (The view-side pumps would, if the frame loop is still alive.)
    startAlertPump();
    cloudcell_defer("platform.show-message", [env, idPositive, guestX1]() {
        // Resolved inside the deferred body, not on the guest path: the
        // ManagedMethod tables cannot be used for these exports (libRealRacing3.so
        // has no DT_SONAME, so the DT_SONAME pass in so_util.cpp never runs for
        // it), which is why cloudcell_natives.h resolves by name.
        const AlertExecuteFn fn = alertExecuteCallback();
        if (!fn) {
            // The name is spelled out in the message on purpose: this is the one
            // failure that a reader cannot act on without it, because the whole
            // bug class here is a name that looks right and is not.
            warning("alert-callback: export "
                    "Java_com_firemint_realracing_MainActivity_alertMessageExecuteCallback "
                    "missing; the dialog stays unanswered\n");
            return;
        }
        // thiz stays NULL deliberately. Measured 20261003 against the DYNSYM
        // entry for this name (st_value=0x12b3c50, st_size=0x28, which is
        // exactly the 9 instructions below): the incoming x1 is never read.
        //   adrp x8,#0x1f6e000 ; ldr x8,[x8,#0x540] ; ldr x8,[x8] ; cbz x8,ret
        //   adrp x8,#0x1f6d000 ; ldr x8,[x8,#0x5a8] ; mov x1,x2 ; ldr x0,[x8]
        //   b #0x12b8ed4      (0x12b8ed4: cbz x1,ret ; br x1)
        // x0 is clobbered before use, so not even the JNIEnv* we pass survives;
        // x1 is overwritten by `mov x1, x2`; and the tail target branches to x1,
        // so the third argument is used as a CODE POINTER. thiz is dead - there
        // is no faithful value to supply, and inventing a plausible object here
        // would convert a legible fault into silent state corruption. The real
        // defect is the third argument, and fixing it needs the guest's own
        // callback address, which lives outside this file.
        jobject thiz = nullptr;
        trace("alert-callback: invoking alertMessageExecuteCallback(%lld) "
              "thiz=%p guestx1=0x%llx%s | measured: 0x12b3c50 reads neither "
              "x0 nor x1, and tail-branches x2 to as code via 0x12b8ed4",
              static_cast<long long>(idPositive),
              static_cast<const void*>(thiz),
              static_cast<unsigned long long>(guestX1),
              guestX1 != 0 ? "" : " (no guest object on this path)");
        fn(reinterpret_cast<JNIEnv*>(env), thiz, idPositive);
    });

    // A/B, 2026-10-04. DEFAULT: drain here, on the caller's own thread.
    //
    // MEASURED: the alert-pump thread reaches its wait and then stops before
    // `reached-drain` -- cloudcell_pump's first act is
    // `std::lock_guard<std::mutex> on g_queue_lock` (cloudcell_defer.cpp:71),
    // which the spinning guest main thread is holding. The answer therefore
    // never arrives, the modal box is never dismissed, and the run ends with
    // the guest waiting on it and ~948,000 unmapped accesses behind it.
    //
    // Draining inline is safe for the reason the comment above startAlertPump
    // already gives (lines 2310-2313): cloudcell_pump takes and drops its own
    // lock inside cloudcell_defer.cpp:50-68 BEFORE any callback runs. Calling
    // it from the caller's own thread is no less safe than calling it from the
    // pump thread, and this is the thread that is not being starved.
    //
    // It is not the fix for whatever makes the guest raise the dialog, and the
    // `fn` call above still fails if the export is missing -- the trace line
    // says so. What it changes is whether the run stops at the first dialog or
    // continues past it, and what the guest does next is the only information
    // left that this investigation has not already collected.
#ifndef RR3_ALERT_INLINE_DRAIN
#define RR3_ALERT_INLINE_DRAIN 1
#endif
    if (RR3_ALERT_INLINE_DRAIN) {
        cloudcell_pump("alert-inline", false);
    }
}

void gateAnswerShowMessage(const ShowMessageCall& call, uintptr_t env,
                           uintptr_t guestX1) {
    if (!call.parsed) {
        return;
    }
    alertAnswerPositiveImpl(env, call.idPositive, guestX1);
}

// Which JNI slot entered jniCallVoidMethodV.
//
// Slots 61 (CallVoidMethod) and 62 (CallVoidMethodV) share one handler but pass
// DIFFERENT arg layouts: 62 hands over a `jobjject*` array, while 61 hands over
// a `va_list*` (see the wrapper below). Indexing one as the other yields
// garbage that still looks like a pointer -- the same failure shape as the old
// baseOk probe, which manufactured confident zeros for six rounds. The entry
// site therefore rides on every Cloudcell line instead of being inferred.
//
// The definition lives next to the boolean slot, which needs it first; this
// site just refers to it.
extern thread_local const char* t_jniVoidEntry;

// The Cloudcell HttpRequest facade's Java classpath, as the GUEST spells it.
//
// MEASURED 2026-10-19 against reverse/native/arm64/libRealRacing3.so
// (33,110,472 B): the guest's .rodata carries
// "com/firemonkeys/cloudcellapi/HttpRequest" and the string
// "com/firemonkeys/cloudcellapi/CC_HttpRequest_Class" appears ZERO times. The
// same holds for the natives: Java_..._HttpRequest_{error,complete,data,header}
// Callback are all present, Java_..._CC_1HttpRequest_1Class_errorCallback is
// not.
//
// That contradicts cc_http_request.cpp, which registers
// "com/firemonkeys/cloudcellapi/CC_HttpRequest_Class" and resolves
// "..._CC_1HttpRequest_1Class_errorCallback", and whose header claims the
// opposite was "Verified against the disassembly ... at 0x957bd0". 0x957bd0 is
// below this binary's .text (which starts at 0x988000). There is only one
// guest in use -- three byte-identical 33,110,472 B copies plus an unrelated
// 2013 PS Vita build that is not loaded -- so this is not an armhf/arm64 mixup.
//
// Matched by suffix, not equality, because FindClass may hand back a spelling
// that differs in the package prefix while the leaf class is the same.
const char* cloudcellClass(uintptr_t methodId) {
    const JniMethodRecord* method = findJniMethod(methodId);
    if (method == nullptr) {
        return nullptr;
    }
    const char* cls = className(method->clazz);
    if (cls == nullptr) {
        return nullptr;
    }
    // Any Cloudcell class, not just HttpRequest. The first cut matched the
    // HttpRequest leaf only, which put the dispatch block below out of reach of
    // every other Cloudcell call; the second cut compared the package as a
    // PREFIX, which also matched nothing, because the classpath the guest uses
    // starts "com/firemonkeys/" and only then reaches "cloudcellapi/".
    // A live run proved both: cc-dispatch=0 lines while jni-void showed
    // class=com/firemonkeys/cloudcellapi/AndroidAccountManager right beside it.
    //
    // Substring, not prefix and not full equality: the package can be spelled
    // with or without a leading path by different FindClass callers, and the
    // leaf alone would collide across packages.
    static const char kPkg[] = "cloudcellapi/";
    const size_t pkgLen = sizeof(kPkg) - 1;
    for (size_t i = 0; cls[i] != '\0'; ++i) {
        if (cls[i] != kPkg[0]) {
            continue;
        }
        size_t k = 1;
        while (k < pkgLen && cls[i + k] == kPkg[k]) {
            ++k;
        }
        if (k == pkgLen) {
            return cls;
        }
    }
    return nullptr;
}

// True when `cls` names the HttpRequest facade specifically, i.e. the leaf past
// the package is HttpRequest.
bool cloudcellClassIsHttpRequest(const char* cls) {
    static const char kLeaf[] = "cloudcellapi/HttpRequest";
    const size_t leafLen = sizeof(kLeaf) - 1;
    size_t clsLen = 0;
    while (cls[clsLen] != '\0') {
        ++clsLen;
    }
    if (clsLen < leafLen) {
        return false;
    }
    for (size_t i = 0; i < leafLen; ++i) {
        if (cls[clsLen - leafLen + i] != kLeaf[i]) {
            return false;
        }
    }
    return true;
}

// Cloudcell HttpRequest callback state, keyed by the JNI object handle the
// guest passes on each call. A request object's callback arrives on init() and
// is needed again on post(); the guest owns the object's lifetime, so this
// table only ever holds a borrowed handle and never frees anything.
struct CloudcellHttpRequestSlot {
    uintptr_t object;
    uint64_t callback;
};
constexpr size_t kCloudcellHttpRequestSlots = 64;
Mutex g_ccHttpSlotsMutex{};
CloudcellHttpRequestSlot g_ccHttpSlots[kCloudcellHttpRequestSlots]{};

// Which host table, if any, an address belongs to.
//
// Answers "who handed the guest this handle", which a refusal alone does not.
// The ccdisp=2 run refused setUserIdentifier and login with the SAME receiver
// 0x80f703f1 -- an odd address, so not a slot of g_fakeObjectPool (those are
// 16-byte aligned by construction). Every other producer in this file has its
// own table, and which one it is decides whether the receiver can be trusted
// to carry instance fields at all.
//
// Returns a static string, never allocates. Range-then-magic, in both
// directions: the magic alone would accept a stray pointer that happens to
// collide, and the range alone would accept any interior pointer.
const char* hostHandleOwner(uintptr_t address) {
    if (address == 0) {
        return nullptr;
    }
    // Registry first. It is authoritative because producers write to it.
    if (const char* producer = hostHandleProducer(address)) {
        return producer;
    }
    // Range table second, and only as a fallback that says "unattributed" --
    // its previous version named a table and was wrong, which is worse than
    // admitting it does not know.
    struct Range {
        const void* base;
        size_t bytes;
    };
    const Range ranges[] = {
        {g_fakeObjectPool, sizeof(g_fakeObjectPool)},
        {g_namedObjects, sizeof(g_namedObjects)},
        {g_textureInfos, sizeof(g_textureInfos)},
        {g_byteArrays, sizeof(g_byteArrays)},
        {g_jniStrings, sizeof(g_jniStrings)},
        {g_fakeClasses, sizeof(g_fakeClasses)},
        {g_jniMethods, sizeof(g_jniMethods)},
        {g_fakeFonts, sizeof(g_fakeFonts)},
        {&g_fakeObjectObject, 1},
    };
    for (const Range& range : ranges) {
        const uintptr_t low = reinterpret_cast<uintptr_t>(range.base);
        const uintptr_t high = low + range.bytes;
        if (address < low || address >= high) {
            continue;
        }
        const uintptr_t offset = address - low;
        (void)offset;
        // Not a switch: switch over a pointer has no integer promotion to case
        // on, and this failed to compile exactly once.
        if (range.base == static_cast<const void*>(g_fakeObjectPool)) {
            return "g_fakeObjectPool/FOBJ";
        }
        if (range.base == static_cast<const void*>(g_namedObjects)) {
            return "g_namedObjects/CMPO";
        }
        if (range.base == static_cast<const void*>(g_textureInfos)) {
            return "g_textureInfos/TEXI";
        }
        if (range.base == static_cast<const void*>(g_byteArrays)) {
            return "g_byteArrays/ARRB";
        }
        if (range.base == static_cast<const void*>(g_jniStrings)) {
            return "g_jniStrings/RR3S";
        }
        if (range.base == static_cast<const void*>(g_fakeClasses)) {
            return "g_fakeClasses/CLSS";
        }
        if (range.base == static_cast<const void*>(g_jniMethods)) {
            return "g_jniMethods/RR3M";
        }
        if (range.base == static_cast<const void*>(g_fakeFonts)) {
            return "g_fakeFonts/FNTO";
        }
        return "host range, unattributed";
    }
    return "not a handle from this file";
}

// Resolve a guest classpath against the ManagedMethod registry.
//
// Matched on the tail, for the same reason cloudcellHttpRequestClass does:
// FindClass may hand back a spelling that differs in the package prefix while
// the leaf class is the same. Matching the FULL path would silently miss
// anything registered without its package, and matching only the leaf would
// collide across packages.
const Class* managedClassFor(const char* classpath) {
    if (classpath == nullptr) {
        return nullptr;
    }
    for (const Class* clazz : ClassRegistry::get_class_registry()) {
        if (clazz == nullptr) {
            continue;
        }
        if (rawEquals(clazz->classpath, classpath) ||
            rawEquals(clazz->classname, classpath)) {
            return clazz;
        }
        const char* leaf = clazz->classname;
        size_t leafLen = 0;
        while (leaf[leafLen] != '\0') {
            ++leafLen;
        }
        size_t pathLen = 0;
        while (classpath[pathLen] != '\0') {
            ++pathLen;
        }
        if (pathLen > leafLen) {
            const char* tail = classpath + (pathLen - leafLen);
            if (rawEquals(tail, leaf)) {
                return clazz;
            }
        }
    }
    return nullptr;
}

// Resolve a method inside a Class. Tables are NULL-terminated, not length-
// counted: every one of them ends with a {NULL} entry (cc_services.cpp:105,
// cc_http_request.cpp:140, and so on), so the loop has to stop on a null name
// rather than on a count.
const ManagedMethod* managedMethodFor(const Class* clazz, const char* name) {
    if (clazz == nullptr || clazz->managed_methods == nullptr) {
        return nullptr;
    }
    for (const ManagedMethod* method = clazz->managed_methods; method->name != nullptr;
         ++method) {
        if (rawEquals(method->name, name)) {
            return method;
        }
    }
    return nullptr;
}

// Fallback for a method whose class could not be resolved.
//
// WHY THIS EXISTS
// ---------------
// login, setUserIdentifier, writeWithTitle, createControllerManager and
// setThresholdLevel all arrive with class=(none), because they are instance
// methods resolved through jniGetObjectClass, and that answers the shared
// g_fakeClassObject sentinel for every object that is not a Font
// (jniGetObjectClass, the Font branch is the only special case). So the class
// half of the lookup is unavailable for exactly the calls that matter most --
// login is the one the "Invalid DeviceId!" line is about.
//
// WHAT THIS IS NOT
// ----------------
// This does NOT make the object identity question go away. It sidesteps it:
// the class stays unknown, the object stays the shared sentinel, and the method
// is found by its name alone. Any ManagedMethod that writes instance fields is
// still writing into that one-byte global, so ccdisp=2 must stay off until
// jniNewObjectV hands out real per-object storage.
//
// Only a name that resolves in EXACTLY ONE registered class is accepted. An
// ambiguous name is reported and skipped rather than guessed at.
const ManagedMethod* managedMethodByNameAlone(const char* name,
                                              const char** whichClass) {
    const ManagedMethod* only = nullptr;
    const Class* onlyClass = nullptr;
    int hits = 0;
    for (const Class* clazz : ClassRegistry::get_class_registry()) {
        const ManagedMethod* method = managedMethodFor(clazz, name);
        if (method == nullptr) {
            continue;
        }
        ++hits;
        only = method;
        onlyClass = clazz;
    }
    if (hits == 1 && onlyClass != nullptr) {
        if (whichClass != nullptr) {
            *whichClass = onlyClass->classpath;
        }
        return only;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// The guest's JNI variadic argument block
// ---------------------------------------------------------------------------
//
// MEASURED 2026-10-21 from the guest's own disassembly
// (reverse/native/arm64/libRealRacing3.so).
//
// The guest never calls JNIEnv::CallVoidMethod with loose arguments. It has
// exactly one variadic helper, guest 0xba7af8, and 149 call sites use it:
//
//     stp  x3, x4, [x29, #-0x78]   ; x3..x7 -> the GP register save area
//     stp  x5, x6, [x29, #-0x68]
//     stur x7,   [x29, #-0x58]
//     stp  q0, q1, [sp]            ; q0..q7 -> the vector save area
//     ...
//     stp  x12, x10, [x29, #-0x28] ; the 32-byte block
//     stp  x9,  x8,  [x29, #-0x18]
//     ldp  q0, q1, [x29, #-0x28]
//     stp  q0, q1, [x29, #-0x50]
//     sub  x3, x29, #0x50          ; the block IS the va_list
//     ldr  x8, [x8, #0x1f0]        ; JNI table slot 62 = CallVoidMethodV
//     blr  x8
//
// So the fourth argument the port receives for slot 62 is NOT a jvalue array.
// It is the guest's own va_list:
//
//     [0]  the caller's outgoing stack argument area
//     [1]  the TOP of the general-purpose register save area
//     [2]  the TOP of the vector register save area
//     [3]  packed offsets
//
// The general-purpose arguments are one 8-byte slot each, at [top-0x28] (the
// first, x3), [top-0x20] (x4), [top-0x18], [top-0x10] and [top-0x08]; the
// vector arguments are 16-byte slots ending at the vector top.
//
// WHAT THIS COST (measured, Eden archive 20261020-234046-eden-loginfix): the
// port read the block as a flat jvalue array, so for the guest's
// "Constructor(long,long)" call it took the block's own words as the two
// longs: callback=0x10826fbda0 (the stack-area pointer) and
// user=0x10826fbd30 (the save-area top, which is the block's own address).
// Both are stack addresses. The real values are the guest's continuation code
// address and the C++ object pointer.
//
// The guest's own numbers for that call, for comparison (same archive): the
// guest resolves GetMethodID(cls, "Constructor", "(JJ)V") on
// com/firemonkeys/cloudcellapi/AndroidAccountManager at guest 0x1ce6c88 and
// 0x1ce6e60, and passes the first long from the relocated global 0x1f7e278,
// whose .rela.dyn addend is 0x1ce6e2c - a guest CODE address, the
// continuation the guest's own LoginCompleteCallback trampoline at 0x1ce7318
// tail-branches to.
//
// kMaxGuestVarArgs is declared next to the boolean slot's forward
// declaration, because that slot needs the same unpacker.

// Unpacks the guest's variadic block into a jvalue array, using the guest's
// own JNI signature for the layout. Returns how many arguments were written.
static size_t decodeGuestVarArgs(const void* block, const char* signature,
                                 jvalue* out, size_t maxOut) {
    if (block == nullptr || signature == nullptr || out == nullptr) {
        return 0;
    }
    const uint64_t* words = static_cast<const uint64_t*>(block);
    const uintptr_t stackArea = static_cast<uintptr_t>(words[0]);
    const uintptr_t gpTop = static_cast<uintptr_t>(words[1]);
    const uintptr_t fpTop = static_cast<uintptr_t>(words[2]);

    const char* open = nullptr;
    for (const char* p = signature; *p != '\0'; ++p) {
        if (*p == '(') {
            open = p + 1;
            break;
        }
    }
    if (open == nullptr) {
        return 0;
    }

    size_t gpIndex = 0;    // which general-purpose slot this argument uses
    size_t fpIndex = 0;    // which vector slot
    size_t stackIndex = 0; // overflow arguments already taken from the stack
    size_t written = 0;

    for (const char* p = open; *p != '\0' && *p != ')';) {
        char type = *p++;
        if (type == '[') {
            while (*p == '[') {
                ++p;
            }
            if (*p == 'L') {
                while (*p != '\0' && *p != ';') {
                    ++p;
                }
                if (*p == ';') {
                    ++p;
                }
            }
            type = 'L';
        } else if (type == 'L') {
            while (*p != '\0' && *p != ';') {
                ++p;
            }
            if (*p == ';') {
                ++p;
            }
        }
        if (written >= maxOut) {
            break;
        }

        uint64_t raw = 0;
        if (type == 'F' || type == 'D') {
            if (fpIndex < 8 && fpTop != 0) {
                raw = *reinterpret_cast<const uint64_t*>(fpTop - 0x80 + 16 * fpIndex);
            } else if (stackArea != 0) {
                raw = *reinterpret_cast<const uint64_t*>(stackArea + 8 * stackIndex);
                ++stackIndex;
            }
            ++fpIndex;
        } else {
            if (gpIndex < 5 && gpTop != 0) {
                raw = *reinterpret_cast<const uint64_t*>(gpTop - 0x28 + 8 * gpIndex);
            } else if (stackArea != 0) {
                raw = *reinterpret_cast<const uint64_t*>(stackArea + 8 * stackIndex);
                ++stackIndex;
            }
            ++gpIndex;
        }
        if (type == 'F') {
            // A float argument is PROMOTED to double in a variadic call, and
            // the guest does the promotion explicitly (guest 0x12a77dc:
            // "fcvt d0, s0"). The block therefore holds a double, and the
            // array-form dispatcher reads a jvalue.f -- which would be the
            // LOW HALF of the double's bit pattern. Narrow it here.
            //
            // GlyphVector.initWithParagraph(Font, String, float, float, int,
            // int) is the call this exists for: its two float arguments are
            // the wrap width and the height limit.
            double promoted = 0.0;
            __builtin_memcpy(&promoted, &raw, sizeof(promoted));
            out[written].f = static_cast<jfloat>(promoted);
        } else if (type == 'D') {
            double promoted = 0.0;
            __builtin_memcpy(&promoted, &raw, sizeof(promoted));
            out[written].d = promoted;
        } else {
            out[written].l = reinterpret_cast<jobject>(static_cast<uintptr_t>(raw));
        }
        ++written;
    }
    return written;
}

void jniCallVoidMethodV(uintptr_t env, uintptr_t object,
                       uintptr_t methodId, void* args) {
    ScopedJniTimer jniTimer;
    // `env` is the JNIEnv the guest passed.
    const char* name = jniMethodName(methodId);
    jniTimer.set(classifyJniCall(name), name);
    jniPairMark("enter", name, methodId, 0);
    if (name == nullptr) {
        // The SLOT was reached and the id was not resolvable. Those are two
        // different failures and they look identical from the guest's side -
        // the call returns and nothing happens - so a run has to be able to
        // tell them apart.
        //
        // This is also the honest form of the "not wired" question. Slot 62 IS
        // wired: g_jniTable[62] = jniCallVoidMethodV, and that handler carries
        // the ManagedMethod dispatch. A call that arrives here and does not
        // dispatch is an ID problem, not a slot problem.
        static unsigned s_unresolvedLines = 0;
        if (s_unresolvedLines < 16) {
            ++s_unresolvedLines;
            char line[192];
            __builtin_snprintf(line, sizeof(line),
                               "slot=62 mid=0x%llx sentinel=%d table=%u/%u",
                               (unsigned long long)methodId,
                               methodId == reinterpret_cast<uintptr_t>(&g_fakeMethodId)
                                   ? 1 : 0,
                               (unsigned)g_jniMethodCount,
                               (unsigned)kMaxJniMethods);
            guestViewWideLog("jni-void-unresolved",
                             static_cast<unsigned long long>(methodId),
                             static_cast<unsigned long long>(object), line);
        }
        return;
    }

    // --- Cloudcell HttpRequest fast-fail, added 2026-10-19 ------------------
    //
    // Why here and not in jni_compat/classes/cc_http_request.cpp: that file's
    // logic is already right (it answers "the transfer failed", which is what
    // HttpThread.java emits when openConnection() throws and responseCode is
    // still 0). It is unreachable. jniGetMethodID returns a JniMethodRecord*,
    // not a ManagedMethod*, nothing dispatches into ClassRegistry, and the
    // [jni] GetMethodID marker only exists in this file's rawLog. So editing
    // names there would have produced code that looks correct and never runs.
    //
    // UNBUDGETED on purpose: HttpRequest methods are a handful of calls per run,
    // and this line is the only thing that can say whether the guest calls
    // post() at all, through which slot, and with what callback. Under the
    // shared 64-line per-call budget it would have been the first thing dropped.
    const char* ccClass = cloudcellClass(methodId);
    if (ccClass != nullptr) {
        const bool isHttpRequest = cloudcellClassIsHttpRequest(ccClass);
        const bool isInit = rawEquals(name, "init");
        const bool isPost = rawEquals(name, "post");
        const bool isClose = rawEquals(name, "close");
        if (rr3::gfxPerCallLog()) {
            char detail[256];
            __builtin_snprintf(detail, sizeof(detail),
                               "entry=%s class=%s method=%s static=%d obj=%p args=%p",
                               t_jniVoidEntry, ccClass, name,
                               findJniMethod(methodId)->isStatic ? 1 : 0,
                               (void *)object, args);
            guestViewWideLog("cc-http-void", static_cast<unsigned long long>(methodId),
                             static_cast<unsigned long long>(object), detail);
        }

        if (isHttpRequest && isInit) {
            // Only slot 62 is unpacked here. Slot 61's fourth argument is a
            // va_list* the CALLER owns and the guest never uses for this
            // class (it always goes through the variadic helper 0xba7af8,
            // which is slot 62); the line above records which entry happened,
            // so a slot-61 run is visible instead of silently mis-parsed.
            if (rawEquals(t_jniVoidEntry, "62") && args != nullptr) {
                // Slot 62's fourth argument is the GUEST's va_list, NOT a
                // jvalue array - see decodeGuestVarArgs. Reading the block as
                // a flat array handed this capture the block's own header
                // words (the stack-area pointer and the save-area top) instead
                // of the arguments, which is the same mistake the dispatch
                // block below was already fixed for.
                //
                // The guest's init is
                //   init(String userAgent, String method, String url,
                //        byte[] body, int readCapacity, long callback,
                //        boolean, double, boolean, boolean, int)
                // (decompiled com/firemonkeys/cloudcellapi/HttpRequest.java),
                // so the callback is parameter 5.
                const JniMethodRecord* rec = findJniMethod(methodId);
                const char* sig = rec != nullptr && rec->signature[0] != '\0'
                                      ? rec->signature
                                      : nullptr;
                jvalue decoded[kMaxGuestVarArgs];
                __builtin_memset(decoded, 0, sizeof(decoded));
                const size_t argc =
                    sig != nullptr
                        ? decodeGuestVarArgs(args, sig, decoded, kMaxGuestVarArgs)
                        : 0;
                const uint64_t callback =
                    argc >= 6
                        ? static_cast<uint64_t>(
                              reinterpret_cast<uintptr_t>(decoded[5].l))
                        : 0;
                int capturedSlot = -1;
                mutexLock(&g_ccHttpSlotsMutex);
                for (size_t i = 0; i < kCloudcellHttpRequestSlots; ++i) {
                    if (g_ccHttpSlots[i].object == object ||
                        g_ccHttpSlots[i].object == 0) {
                        g_ccHttpSlots[i].object = object;
                        g_ccHttpSlots[i].callback = callback;
                        capturedSlot = static_cast<int>(i);
                        break;
                    }
                }
                mutexUnlock(&g_ccHttpSlotsMutex);
                if (capturedSlot >= 0) {
                    char got[128];
                    __builtin_snprintf(got, sizeof(got),
                                       "init-captured callback=0x%llx slot=%d",
                                       (unsigned long long)callback,
                                       capturedSlot);
                    guestViewWideLog("cc-http-callback",
                                     static_cast<unsigned long long>(callback),
                                     static_cast<unsigned long long>(object), got);
                }
            } else {
                guestViewWideLog("cc-http-callback",
                                 static_cast<unsigned long long>(object),
                                 static_cast<unsigned long long>(methodId),
                                 "init seen but args NOT indexed (entry is not 62)");
            }
        } else if (isHttpRequest && isPost) {
            uint64_t callback = 0;
            mutexLock(&g_ccHttpSlotsMutex);
            for (size_t i = 0; i < kCloudcellHttpRequestSlots; ++i) {
                if (g_ccHttpSlots[i].object == object) {
                    callback = g_ccHttpSlots[i].callback;
                    break;
                }
            }
            mutexUnlock(&g_ccHttpSlotsMutex);
            guestViewWideLog("cc-http-callback",
                             static_cast<unsigned long long>(callback),
                             static_cast<unsigned long long>(object),
                             callback != 0 ? "post has a callback"
                                           : "post has NO callback (init never seen)");
        } else if (isHttpRequest && isClose) {
            int releasedSlot = -1;
            mutexLock(&g_ccHttpSlotsMutex);
            for (size_t i = 0; i < kCloudcellHttpRequestSlots; ++i) {
                if (g_ccHttpSlots[i].object == object) {
                    g_ccHttpSlots[i].object = 0;
                    g_ccHttpSlots[i].callback = 0;
                    releasedSlot = static_cast<int>(i);
                    break;
                }
            }
            mutexUnlock(&g_ccHttpSlotsMutex);
            if (releasedSlot >= 0) {
                char got[96];
                __builtin_snprintf(got, sizeof(got),
                                   "slot-released slot=%d", releasedSlot);
                guestViewWideLog("cc-http-callback",
                                 static_cast<unsigned long long>(object),
                                 static_cast<unsigned long long>(methodId), got);
            }
        }
    }

    // --- ManagedMethod dispatch (ccdisp) ------------------------------------
    //
    // Kept OUTSIDE the ccClass block, and that placement is the whole fix.
    // login and setUserIdentifier arrive with ccClass == nullptr -- they are
    // instance methods resolved through jniGetObjectClass, which answers the
    // shared class sentinel for every object that is not a Font. They are the
    // calls worth dispatching most: login is what the "Invalid DeviceId!"
    // line is about. Two earlier attempts put this block inside the ccClass
    // test, where the name-only fallback below could never be reached.
    {
        //
        // Skipped deliberately:
        //   * takes_class methods. RegisterNonVirtual wants a jclass between
        //     the object and the argument block and there is none to hand it;
        //     calling the four-argument dispatcher with three reads one
        //     register past the va_list (jni_internals.h says so about
        //     AudioTrack.write). That covers <init>.
        //   * any class outside Cloudcell, for now.
        //
        // The name match is reported whether or not it succeeds. A miss here is
        // the interesting case, not a non-event.
        const int dispatchLevel = ::rr3::gfxCloudcellDispatch();
        if (dispatchLevel > 0) {
            // The class this call resolved to, and -- when it resolved to
            // nothing -- a lookup by method name alone. login and
            // setUserIdentifier arrive here with class=(none) because they are
            // instance methods resolved through jniGetObjectClass, which
            // answers the shared g_fakeClassObject sentinel for every non-Font
            // object. Those are exactly the calls worth dispatching, so a
            // unique name match is accepted and the guessed class is printed.
            //
            // Only a name present in EXACTLY ONE registered class qualifies;
            // managedMethodByNameAlone returns null for an ambiguous one.
            //
            // The class comes from the guest's own method id. It used to come
            // from cloudcellClass(), which only knows the Cloudcell classes,
            // so every other class was reported as "class=(none)" even when
            // the guest had resolved it -- com/firemint/realracing/GlyphVector
            // included, which is why the probe said "no class, no unique
            // name" for a class the guest had named 23,411 times.
            const JniMethodRecord* dispatchRec = findJniMethod(methodId);
            const char* dispatchClass =
                dispatchRec != nullptr ? className(dispatchRec->clazz) : nullptr;
            const char* guessClass = nullptr;
            const ManagedMethod* byNameOnly = nullptr;
            const Class* clazz =
                dispatchClass != nullptr ? managedClassFor(dispatchClass) : nullptr;
            const ManagedMethod* method =
                clazz != nullptr ? managedMethodFor(clazz, name) : nullptr;
            if (method == nullptr) {
                // The name-only fallback stays: a class the port has not
                // registered can still carry a method another class
                // declares, and that is how the Cloudcell facades were
                // reached before the class was known.
                byNameOnly = managedMethodByNameAlone(name, &guessClass);
                method = byNameOnly;
            }
            const char* verdict = method == nullptr
                                      ? (clazz == nullptr ? "no class, no unique name"
                                                          : "no method")
                                      : (method->takes_class ? "skipped takes_class"
                                                             : "MATCH");
            if (rr3::gfxPerCallLog()) {
                char dd[256];
                __builtin_snprintf(dd, sizeof(dd),
                                   "level=%d class=%s method=%s -> %s static=%d obj=%p",
                                   dispatchLevel,
                                   dispatchClass != nullptr
                                       ? dispatchClass
                                       : (guessClass != nullptr ? guessClass : "(none)"),
                                   name, verdict,
                                   method != nullptr ? (method->is_static_method ? 1 : 0) : -1,
                                   (void *)object);
                guestViewWideLog("cc-dispatch", static_cast<unsigned long long>(methodId),
                                 static_cast<unsigned long long>(object), dd);
            }

            // INTERLOCK: ccdisp=2 with objid=0 is not merely discouraged, it
            // is refused. aam_constructor stores two jlongs at self+0 and
            // self+8, and with objid=0 that self is &g_fakeObjectObject, one
            // byte wide at jni_bridge.cpp:129. Executing would put 16 bytes
            // into 1 byte of host globals. The refusal is logged rather than
            // silent, so a run that thinks it dispatched something did not.
            if (dispatchLevel >= 2 && !::rr3::gfxObjectIdentity()) {
                guestViewWideLog("cc-dispatch",
                                 static_cast<unsigned long long>(methodId),
                                 static_cast<unsigned long long>(object),
                                 "REFUSED ccdisp=2 while objid=0: the shared "
                                 "one-byte object handle cannot hold instance "
                                 "fields. Set objid=1 first.");
            } else if (dispatchLevel >= 2 && method != nullptr &&
                       !method->takes_class) {
                // INTERLOCK 2: the receiver must be one of OUR objects.
                //
                // A ManagedMethod casts its jobject to the facade type and
                // writes instance fields through it, so `object` has to point
                // at storage we own. The ccdisp=2 run on 2026-10-19
                // (archive 20261019-115624-ccdisp7) shows what happens without
                // this: setUserIdentifier arrived with obj=0x80fae3f1, an odd
                // address that cannot be a 16-byte-aligned slot of our pool,
                // and the stub stored 8 bytes there anyway. Frames went 16320
                // -> 15 and Sub Sync Queued 13 -> 10790.
                //
                // Not asserted as the cause -- the wedge was also blamed on a
                // census enters/exits pair this very file documents as an
                // artifact. It is a reachable write into an address we did not
                // allocate, which is worth refusing regardless of whether it
                // was the thing that broke the run.
                const FakeObjectHeader* owned = fakeObjectHeaderFor(object);
                if (owned == nullptr) {
                    if (rr3::gfxPerCallLog()) {
                        const char* owner = hostHandleOwner(object);
                        char why[256];
                        __builtin_snprintf(why, sizeof(why),
                                           "REFUSED %s.%s: receiver %p is not a pool "
                                           "object; it belongs to %s, which carries no "
                                           "class and no room for instance fields",
                                           method->clazz != nullptr && method->clazz->classname
                                                   ? method->clazz->classname
                                                   : "?",
                                           name, (void *)object,
                                           owner != nullptr ? owner : "nothing in this file");
                        guestViewWideLog("cc-dispatch",
                                         static_cast<unsigned long long>(methodId),
                                         static_cast<unsigned long long>(object), why);
                    }
                } else if (rawEquals(t_jniVoidEntry, "62") && args != nullptr) {
                    // Slot 62 is JNIEnv::CallVoidMethodV, whose fourth argument
                    // is a va_list - NOT a jvalue array. The guest builds that
                    // va_list in its own variadic helper (guest 0xba7af8), and
                    // the layout is fixed by that helper's disassembly; see
                    // decodeGuestVarArgs above for the whole story.
                    //
                    // The array-form dispatcher reads its arguments from a
                    // jvalue array, so the block has to be unpacked first.
                    // Reading the block raw (the old behaviour) handed the
                    // dispatcher the block's own header words, which is why
                    // the guest's "Constructor(long,long)" arrived with two
                    // stack addresses instead of the callback and the user
                    // handle.
                    const JniMethodRecord* rec = findJniMethod(methodId);
                    const char* sig = rec != nullptr && rec->signature[0] != '\0'
                                          ? rec->signature
                                          : method->signature;
                    jvalue argv[kMaxGuestVarArgs];
                    __builtin_memset(argv, 0, sizeof(argv));
                    const size_t argc =
                        decodeGuestVarArgs(args, sig, argv, kMaxGuestVarArgs);

                    // One capped line for the class that matters, so a run can
                    // say what the guest actually passed instead of leaving it
                    // to be re-derived.
                    if (isAndroidAccountManagerClass(rec != nullptr ? rec->clazz : 0)) {
                        static unsigned s_aamArgLines = 0;
                        if (s_aamArgLines < 8) {
                            ++s_aamArgLines;
                            const uintptr_t bias = resolveMainImageLoadBias();
                            const uint64_t cb =
                                argc >= 1
                                    ? static_cast<uint64_t>(
                                          reinterpret_cast<uintptr_t>(argv[0].l))
                                    : 0;
                            const uint64_t user =
                                argc >= 2
                                    ? static_cast<uint64_t>(
                                          reinterpret_cast<uintptr_t>(argv[1].l))
                                    : 0;
                            char details[256];
                            __builtin_snprintf(
                                details, sizeof(details),
                                "method=%s sig=%s argc=%u block=%p cb=0x%llx cb_rr3=%s "
                                "user=0x%llx",
                                name, sig != nullptr ? sig : "(null)",
                                (unsigned)argc, args, (unsigned long long)cb,
                                cb > bias ? "yes" : "no", (unsigned long long)user);
                            guestViewWideLog("aam-varargs",
                                             (unsigned long long)methodId,
                                             (unsigned long long)object, details);
                        }
                    }

                    using Fn = void (*)(JNIEnv*, jobject, jvalue*);
                    reinterpret_cast<Fn>(method->addr_array)(
                        reinterpret_cast<JNIEnv*>(env),
                        reinterpret_cast<jobject>(object),
                        argv);
                } else {
                    // Slot 61's args really are a va_list*, so the variadic
                    // form is correct there. Deliberately NOT indexed.
                    using Fn = void (*)(JNIEnv*, jobject, va_list);
                    va_list forwarded;
                    va_copy(forwarded, *static_cast<va_list*>(args));
                    reinterpret_cast<Fn>(method->addr_variadic)(
                        reinterpret_cast<JNIEnv*>(env),
                        reinterpret_cast<jobject>(object), forwarded);
                    va_end(forwarded);
                }
            }
        }
    }

    if (rawEquals(name, "enableAccelerometer")) {
        bool enabled = false;
        if (args != nullptr) {
            if (rawEquals(t_jniVoidEntry, "62")) {
                jvalue argv[2];
                __builtin_memset(argv, 0, sizeof(argv));
                if (decodeGuestVarArgs(args, "(Z)V", argv, 2) >= 1) {
                    enabled = (argv[0].z != 0);
                }
            } else {
                va_list ap;
                va_copy(ap, *static_cast<va_list*>(args));
                enabled = (va_arg(ap, int) != 0);
                va_end(ap);
            }
        }
        setGuestAccelEnabled(enabled);
    } else if (rawEquals(name, "showKeyboardInput")) {
        uint64_t cbPtr = 0;
        int32_t maxLen = 64;
        bool upperOnly = false;
        bool alphaNum = false;
        bool isPass = false;
        const char* initial = "";
        if (args != nullptr) {
            if (rawEquals(t_jniVoidEntry, "62")) {
                jvalue argv[8];
                __builtin_memset(argv, 0, sizeof(argv));
                const JniMethodRecord* rec = findJniMethod(methodId);
                const char* sig =
                    (rec != nullptr && rec->signature[0] != '\0')
                        ? rec->signature
                        : "(JIZZZLjava/lang/String;)V";
                const size_t argc = decodeGuestVarArgs(args, sig, argv, 8);
                if (argc >= 1) cbPtr = static_cast<uint64_t>(argv[0].j);
                if (argc >= 2) maxLen = argv[1].i;
                if (argc >= 3) upperOnly = (argv[2].z != 0);
                if (argc >= 4) alphaNum = (argv[3].z != 0);
                if (argc >= 5) isPass = (argv[4].z != 0);
                if (argc >= 6 && argv[5].l != nullptr) {
                    const uintptr_t sPtr = jniGetStringUTFChars(
                        0, reinterpret_cast<uintptr_t>(argv[5].l), 0);
                    if (sPtr != 0) {
                        initial = reinterpret_cast<const char*>(sPtr);
                    }
                }
            } else {
                va_list ap;
                va_copy(ap, *static_cast<va_list*>(args));
                cbPtr = static_cast<uint64_t>(va_arg(ap, jlong));
                maxLen = va_arg(ap, jint);
                upperOnly = (va_arg(ap, int) != 0);
                alphaNum = (va_arg(ap, int) != 0);
                isPass = (va_arg(ap, int) != 0);
                const uintptr_t jstr = va_arg(ap, uintptr_t);
                va_end(ap);
                if (jstr != 0) {
                    const uintptr_t sPtr = jniGetStringUTFChars(0, jstr, 0);
                    if (sPtr != 0) {
                        initial = reinterpret_cast<const char*>(sPtr);
                    }
                }
            }
        }
        queueSwitchKeyboardRequest(cbPtr, maxLen, upperOnly, alphaNum, isPass,
                                   initial);
    } else if (rawEquals(name, "hideKeyboardInput")) {
        cancelSwitchKeyboardRequest();
    }

    if (rawEquals(name, "showMessage") || rawEquals(name, "displayDialog") ||
        rawEquals(name, "ShowDialogBox")) {
        // Guest VA = load bias + ELF virtual address, so the difference is the
        // rr3+offset the census already reports for imports.
        const uintptr_t bias = resolveMainImageLoadBias();
        const uintptr_t ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        char details[192];
        __builtin_snprintf(details, sizeof(details), "method=%s (instance) ra=rr3+%llx",
                           name, (unsigned long long)(ra > bias ? ra - bias : ra));
        guestViewWideLog("gate-void", static_cast<unsigned long long>(methodId),
                         (unsigned long long)ra, details);
    }
    // Was a bare `static unsigned s_voidLog < 40` cap. Moved onto the shared
    // per-call budget so the over-cap calls land in the same suppressed counter
    // as every other site, and so the cap is a relaxed atomic rather than a
    // plain function-local static that several guest threads could race on.
    // Effective cap is now kPerCallLogBudget (64) across the file, not 40 here.
    if (perCallLogAllow("jni-void")) {
        // Class name added 2026-10-19: a bare method name cannot be attributed
        // when several classes define the same one, and "did the guest ever call
        // HttpRequest.post" is unanswerable without it.
        const JniMethodRecord* rec = findJniMethod(methodId);
        const char* cls = rec != nullptr ? className(rec->clazz) : nullptr;
        char line[256];
        __builtin_snprintf(line, sizeof(line), "%s class=%s", name,
                           cls != nullptr ? cls : "(none)");
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "jni-void", 0,
                            static_cast<unsigned long long>(methodId), line);
    }
    ::rr3::censusNoteImportFrom(__builtin_return_address(0), "jni:CallVoidMethod");
    jniPairMark("exit", name, methodId, 0);
    if (rawEquals(name, "hideSplash") || rawEquals(name, "showSplash") ||
        rawEquals(name, "hideLoadingSplash")) {
        guestViewNoteAndroidLog(name);
    }
    // openURL / showMessage / exitApp / extractRes: intentional no-ops.
    // Host owns the surface; opening URLs, dialogs, or finishing the activity
    // would tear down guest progress.
}

void jniCallStaticVoidMethodV(uintptr_t env, uintptr_t clazz,
                              uintptr_t methodId, void* args) {
    ScopedJniTimer jniTimer;
    const char* name = jniMethodName(methodId);
    jniTimer.set(classifyJniCall(name), name);
    if (name == nullptr) {
        return;
    }
    if (rawEquals(name, "showMessage")) {
        // clazz is the guest's own x1 on this call, forwarded only so the
        // shared answer path can report what the guest supplied.
        gateAnswerShowMessage(gateTraceShowMessage(args), env, clazz);
    } else if (g_gateStaticVoidLines < kGateMaxLines) {
        // Every other static void is a no-op below, so a name here is a place
        // where the guest asked for something and got silence. Worth a line:
        // the list is the engine's own "call Java" surface.
        ++g_gateStaticVoidLines;
        const uintptr_t bias = resolveMainImageLoadBias();
        const uintptr_t ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        char details[192];
        __builtin_snprintf(details, sizeof(details), "method=%s ra=rr3+%llx", name,
                           (unsigned long long)(ra > bias ? ra - bias : ra));
        guestViewWideLog("gate-static-void", static_cast<unsigned long long>(methodId),
                         (unsigned long long)ra, details);
    }
    if (rawEquals(name, "hideSplash") || rawEquals(name, "showSplash")) {
        guestViewNoteAndroidLog(name);
    }
    // openURL / exitApp / extractRes: intentional no-ops (extractRes is actually
    // boolean; if bound as void it is still safe). showMessage is not one of
    // them any more - it is answered above, deferred, positive button only.
}

// Non-V CallStaticVoidMethod (slot 141). Wrap the V path.
void jniCallStaticVoidMethod(uintptr_t env, uintptr_t clazz,
                             uintptr_t methodId, ...) {
    ScopedJniTimer jniTimer;
    va_list arguments;
    va_start(arguments, methodId);
    jniCallStaticVoidMethodV(env, clazz, methodId, &arguments);
    va_end(arguments);
}

// Slot 118 CallStaticBooleanMethodV. setGameState(int) returns true when the
// activity instance exists; the host lifecycle already advances g_gameState
// after each callback, so only acknowledge the call here.
uintptr_t jniCallStaticBooleanMethodV(uintptr_t /*env*/, uintptr_t /*clazz*/,
                                      uintptr_t methodId, void* args) {
    ScopedJniTimer jniTimer;
    const char* name = jniMethodName(methodId);
    jniTimer.set(classifyJniCall(name), name);
    if (name == nullptr) {
        return 0;
    }
    if (rawEquals(name, "setGameState")) {
        return 1;
    }
    // ONE KEY, ONE ANSWER.
    //
    // Platform.GetBooleanValueFromRemoteConfig(String) is the guest's Firebase
    // Remote Config query, and the guest asks the SAME method for fourteen
    // different flags -- enable_mtx_tile, override_client_unlock_levels,
    // enable_ad_feature_crew_hire, enable_dynamic_ads, enable_rookie and ten
    // more. The METHOD NAME cannot tell them apart: the key is the ARGUMENT.
    // The name table below answers FALSE for all of them, which is the
    // behaviour this port has always had, and it stays that way for every key
    // except one.
    //
    // "enable_rookie" is the one that matters, because it is the front-end
    // layout gate:
    //
    //   * the guest's cc::RookieChampionshipManager initialiser at 0x1382c50
    //     asks Java for that key and stores the answer in its +8 byte
    //     (0x1382d70 -> 0x1382d78);
    //   * FrontEnd2::EventMapScreen's predicate 0x13833cc requires that byte to
    //     be non-zero before it builds main_menu/main_menu_twosquare.xml
    //     (0xdacf84) instead of main_menu/main_menu_career_page.xml
    //     (0xdad680).
    //
    // The other two predicate terms already hold (measured mgr0c = 0 and
    // *(G+0x47c) = 4), so this answer is the whole lever. gfxRookieHubEnabled()
    // is the "rookiehub=1" switch in sdmc:/switch/rr3-gfx.conf and defaults to
    // OFF, which is exactly the old answer.
    if (rawEquals(name, "GetBooleanValueFromRemoteConfig")) {
        const JniMethodRecord* rec = findJniMethod(methodId);
        const char* sig = rec != nullptr && rec->signature[0] != '\0'
                              ? rec->signature
                              : nullptr;
        jvalue argv[kMaxGuestVarArgs];
        __builtin_memset(argv, 0, sizeof(argv));
        const size_t argc =
            sig != nullptr ? decodeGuestVarArgs(args, sig, argv, kMaxGuestVarArgs)
                           : 0;
        const char* key =
            argc >= 1 ? jniStringValue(reinterpret_cast<uintptr_t>(argv[0].l))
                      : nullptr;
        if (key != nullptr && rr3::gfxPerCallLog()) {
            // The KEY is the whole point of this slot, so it is written down:
            // "the port answered TRUE for enable_rookie" and "the port never saw
            // the key" look identical from the outside otherwise.
            char detail[128];
            __builtin_snprintf(detail, sizeof(detail), "key=%.100s answer=%u",
                               key, gfxRookieHubEnabled() &&
                                           rawEquals(key, "enable_rookie")
                                       ? 1u
                                       : 0u);
            guestViewWideLog("rc-boolean", methodId, 0, detail);
        }
        if (key != nullptr && rawEquals(key, "enable_rookie") &&
            gfxRookieHubEnabled()) {
            return 1;
        }
    }
    const uintptr_t result = platformBoolForMethod(name) ? 1u : 0u;
    if (gateScalarNameInteresting(name)) {
        gateTraceScalar("gate-static-bool", name, result, methodId);
    }
    return result;
}

// Non-V CallStaticBooleanMethod (slot 117). Wrap the V path.
uintptr_t jniCallStaticBooleanMethod(uintptr_t env, uintptr_t clazz,
                                     uintptr_t methodId, ...) {
    ScopedJniTimer jniTimer;
    va_list arguments;
    va_start(arguments, methodId);
    uintptr_t result = jniCallStaticBooleanMethodV(env, clazz, methodId,
                                                   &arguments);
    va_end(arguments);
    return result;
}

// Non-V CallVoidMethod (slot 61). Wrap the V path.
void jniCallVoidMethod(uintptr_t env, uintptr_t object,
                       uintptr_t methodId, ...) {
    ScopedJniTimer jniTimer;
    va_list arguments;
    va_start(arguments, methodId);
    // Mark the entry site so the shared body knows its `args` is a va_list*, not
    // a jobject array. Restored rather than reset to "62" on the way out, so a
    // nested call on this thread cannot be mislabelled as slot 62.
    const char* previousEntry = t_jniVoidEntry;
    t_jniVoidEntry = "61";
    jniCallVoidMethodV(env, object, methodId, &arguments);
    t_jniVoidEntry = previousEntry;
    va_end(arguments);
}

// GetObjectField (slot 95). bmpData on a Font is a real array record with a
// length the guest can read and bytes it can address; the shared sentinel stays
// the answer for every other object so nothing that stores a handle without a
// null check regresses.
uintptr_t jniGetObjectField(uintptr_t /*env*/, uintptr_t object,
                            uintptr_t fieldId) {
    ScopedJniTimer jniTimer;
    FakeFont* font = asFontObject(object);
    if (font != nullptr && rawEquals(jniFieldName(fieldId), "bmpData")) {
        return fontBmpData(font);
    }
    registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeObjectObject),
                       "jniGetObjectField/default-sentinel");
    return reinterpret_cast<uintptr_t>(&g_fakeObjectObject);
}

// GetStaticBooleanField (slot 146) / GetStaticIntField (slot 150).
uintptr_t jniGetStaticBooleanField(uintptr_t /*env*/, uintptr_t /*clazz*/,
                                   uintptr_t /*fieldId*/) {
    ScopedJniTimer jniTimer;
    return 0;
}

int32_t jniGetStaticIntField(uintptr_t /*env*/, uintptr_t /*clazz*/,
                             uintptr_t /*fieldId*/) {
    ScopedJniTimer jniTimer;
    return 0;
}

uintptr_t jniPushLocalFrame(uintptr_t /*env*/, int32_t /*capacity*/) {
    ScopedJniTimer jniTimer;
    return 0; // JNI_OK; sentinel handles are immortal and need no frame.
}

uintptr_t jniPopLocalFrame(uintptr_t /*env*/, uintptr_t result) {
    ScopedJniTimer jniTimer;
    return result;
}

uintptr_t jniGetObjectRefType(uintptr_t /*env*/, uintptr_t /*object*/) {
    ScopedJniTimer jniTimer;
    return 2; // JNIGlobalRefType for the stable fake handles.
}

void* g_jniTable[kJniSlotCount]{};
void* g_vmTable[8]{};

void** g_jniVtable = g_jniTable;  // &g_jniVtable is the JNIEnv handle
void** g_vmVtable = g_vmTable;    // &g_vmVtable is the JavaVM handle

uintptr_t jniGetJavaVM(uintptr_t /*env*/, void** outVm) {
    if (outVm != nullptr) {
        *outVm = &g_vmVtable;
    }
    return 0;  // JNI_OK
}

// Fake JavaVM: a JavaVM is a pointer to a variable holding a
// JNIInvokeInterface table pointer. GetEnv (index 6) and AttachCurrentThread
// (index 4) are implemented; the rest fall back to returning 0.
uintptr_t vmGetEnv(uintptr_t /*vm*/, void** outEnv, uintptr_t /*version*/) {
    if (outEnv != nullptr) {
        *outEnv = &g_jniVtable;
    }
    return 0;  // JNI_OK
}

// AttachCurrentThread(JavaVM*, JNIEnv** outEnv, void* args). getEnv() calls this
// when GetEnv reports JNI_EDETACHED; our GetEnv never does, but Nimble may still
// attach worker threads. Hand back the same single JNIEnv handle.
uintptr_t vmAttachCurrentThread(uintptr_t /*vm*/, void** outEnv,
                                void* /*args*/) {
    if (outEnv != nullptr) {
        *outEnv = &g_jniVtable;
    }
    return 0;  // JNI_OK
}

bool g_bridgeReady = false;

void ensureInitialized() {
    if (g_bridgeReady) {
        return;
    }
    for (size_t slot = 0; slot < kJniSlotCount; ++slot) {
        g_jniTable[slot] = reinterpret_cast<void*>(g_stubTable[slot]);
    }

    // Slots verified against the onCreateJNI decompilation.
    g_jniTable[4] = reinterpret_cast<void*>(&jniGetVersion);          // GetVersion
    g_jniTable[21] = reinterpret_cast<void*>(&jniNewGlobalRef);       // NewGlobalRef
    g_jniTable[23] = reinterpret_cast<void*>(&jniDeleteLocalRef);     // DeleteLocalRef
    g_jniTable[31] = reinterpret_cast<void*>(&jniGetObjectClass);     // GetObjectClass
    g_jniTable[33] = reinterpret_cast<void*>(&jniGetMethodID);        // GetMethodID
    g_jniTable[219] = reinterpret_cast<void*>(&jniGetJavaVM);         // GetJavaVM

    // Common, safely-answerable slots and the high-frequency calls observed
    // in the first onCreateJNI run. These wrappers deliberately do not inspect
    // va_list contents: the guest only needs stable handles/values to complete
    // the platform object binding pass.
    g_jniTable[19] = reinterpret_cast<void*>(&jniPushLocalFrame);          // PushLocalFrame
    g_jniTable[20] = reinterpret_cast<void*>(&jniPopLocalFrame);           // PopLocalFrame
    g_jniTable[29] = reinterpret_cast<void*>(&jniNewObjectV);              // NewObjectV
    g_jniTable[35] = reinterpret_cast<void*>(&jniCallObjectMethodV);        // CallObjectMethodV
    g_jniTable[34] = reinterpret_cast<void*>(&jniCallObjectMethod);         // CallObjectMethod
    g_jniTable[37] = reinterpret_cast<void*>(&jniCallBooleanMethod);        // CallBooleanMethod
    g_jniTable[38] = reinterpret_cast<void*>(&jniCallBooleanMethodV);       // CallBooleanMethodV
    g_jniTable[49] = reinterpret_cast<void*>(&jniCallIntMethod);            // CallIntMethod
    g_jniTable[50] = reinterpret_cast<void*>(&jniCallIntMethodV);           // CallIntMethodV
    g_jniTable[52] = reinterpret_cast<void*>(&jniCallLongMethod);           // CallLongMethod
    g_jniTable[55] = reinterpret_cast<void*>(&jniCallFloatMethod);          // CallFloatMethod
    g_jniTable[56] = reinterpret_cast<void*>(&jniCallFloatMethodV);         // CallFloatMethodV
    g_jniTable[61] = reinterpret_cast<void*>(&jniCallVoidMethod);           // CallVoidMethod
    g_jniTable[62] = reinterpret_cast<void*>(&jniCallVoidMethodV);          // CallVoidMethodV
    g_jniTable[95] = reinterpret_cast<void*>(&jniGetObjectField);           // GetObjectField
    g_jniTable[113] = reinterpret_cast<void*>(&jniGetStaticMethodID);       // GetStaticMethodID
    g_jniTable[114] = reinterpret_cast<void*>(&jniCallStaticObjectMethod);  // CallStaticObjectMethod
    g_jniTable[115] = reinterpret_cast<void*>(&jniCallStaticObjectMethodV); // CallStaticObjectMethodV
    g_jniTable[117] = reinterpret_cast<void*>(&jniCallStaticBooleanMethod); // CallStaticBooleanMethod
    g_jniTable[118] = reinterpret_cast<void*>(&jniCallStaticBooleanMethodV);// CallStaticBooleanMethodV
    g_jniTable[129] = reinterpret_cast<void*>(&jniCallStaticIntMethod);     // CallStaticIntMethod
    g_jniTable[130] = reinterpret_cast<void*>(&jniCallStaticIntMethodV);    // CallStaticIntMethodV
    g_jniTable[141] = reinterpret_cast<void*>(&jniCallStaticVoidMethod);    // CallStaticVoidMethod
    g_jniTable[142] = reinterpret_cast<void*>(&jniCallStaticVoidMethodV);   // CallStaticVoidMethodV
    g_jniTable[146] = reinterpret_cast<void*>(&jniGetStaticBooleanField);   // GetStaticBooleanField
    g_jniTable[150] = reinterpret_cast<void*>(&jniGetStaticIntField);       // GetStaticIntField
    g_jniTable[232] = reinterpret_cast<void*>(&jniGetObjectRefType);        // GetObjectRefType
    g_jniTable[6] = reinterpret_cast<void*>(&jniFindClass);           // FindClass
    g_jniTable[15] = reinterpret_cast<void*>(&jniReturnZero);         // ExceptionOccurred
    g_jniTable[17] = reinterpret_cast<void*>(&jniNoop);               // ExceptionClear
    g_jniTable[22] = reinterpret_cast<void*>(&jniDeleteGlobalRef);    // DeleteGlobalRef
    g_jniTable[24] = reinterpret_cast<void*>(&jniIsSameObject);       // IsSameObject
    g_jniTable[25] = reinterpret_cast<void*>(&jniNewLocalRef);        // NewLocalRef
    g_jniTable[26] = reinterpret_cast<void*>(&jniReturnZero);         // EnsureLocalCapacity
    g_jniTable[94] = reinterpret_cast<void*>(&jniGetFieldID);         // GetFieldID
    g_jniTable[100] = reinterpret_cast<void*>(&jniGetIntField);       // GetIntField
    g_jniTable[102] = reinterpret_cast<void*>(&jniGetFloatField);     // GetFloatField
    g_jniTable[144] = reinterpret_cast<void*>(&jniGetFieldID);        // GetStaticFieldID
    g_jniTable[163] = reinterpret_cast<void*>(&jniNewStringSlot163); // NewString (UTF-16 + length)
    g_jniTable[164] = reinterpret_cast<void*>(&jniGetStringLength);  // GetStringLength
    g_jniTable[165] = reinterpret_cast<void*>(&jniGetStringChars);   // GetStringChars
    g_jniTable[166] = reinterpret_cast<void*>(&jniNoop);             // ReleaseStringChars
    g_jniTable[167] = reinterpret_cast<void*>(&jniNewStringUTF);     // NewStringUTF
    g_jniTable[168] = reinterpret_cast<void*>(&jniGetStringUTFLength); // GetStringUTFLength
    g_jniTable[169] = reinterpret_cast<void*>(&jniGetStringUTFChars); // GetStringUTFChars
    g_jniTable[170] = reinterpret_cast<void*>(&jniNoop);              // ReleaseStringUTFChars
    g_jniTable[171] = reinterpret_cast<void*>(&jniGetArrayLength);     // GetArrayLength
    g_jniTable[176] = reinterpret_cast<void*>(&jniNewByteArray);       // NewByteArray
    g_jniTable[184] = reinterpret_cast<void*>(&jniGetByteArrayElements); // GetByteArrayElements
    g_jniTable[192] = reinterpret_cast<void*>(&jniReleaseByteArrayElements); // ReleaseByteArrayElements
    g_jniTable[200] = reinterpret_cast<void*>(&jniGetByteArrayRegion); // GetByteArrayRegion
    g_jniTable[208] = reinterpret_cast<void*>(&jniSetByteArrayRegion); // SetByteArrayRegion
    g_jniTable[215] = reinterpret_cast<void*>(&jniRegisterNatives);  // RegisterNatives
    g_jniTable[216] = reinterpret_cast<void*>(&jniUnregisterNatives);// UnregisterNatives
    g_jniTable[228] = reinterpret_cast<void*>(&jniReturnZero);        // ExceptionCheck

    // The one-byte sentinels are handles too, and the one the dispatch
    // interlock keeps rejecting is at an ODD address -- so it cannot be the
    // start of any struct array element, whose alignment is at least 4. That
    // leaves exactly this set. Registering them here means a receiver that
    // happens to be one is attributed instead of coming back "unattributed"
    // (archive 20261019-123742-hreg2, receiver 0x80c0e401).
    registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeActivityObject),
                       "sentinel/g_fakeActivityObject");
    registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeClassObject),
                       "sentinel/g_fakeClassObject");
    registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeMethodId),
                       "sentinel/g_fakeMethodId");
    registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeFieldId),
                       "sentinel/g_fakeFieldId");
    registerHostHandle(reinterpret_cast<uintptr_t>(&g_fakeObjectObject),
                       "sentinel/g_fakeObjectObject");

    for (size_t slot = 0; slot < 8; ++slot) {
        g_vmTable[slot] = reinterpret_cast<void*>(&jniSlotStub<0>);
    }
    // JNIInvokeInterface layout: [0..2] reserved, [3] DestroyJavaVM,
    // [4] AttachCurrentThread, [5] DetachCurrentThread, [6] GetEnv,
    // [7] AttachCurrentThreadAsDaemon. Both JNI_OnLoad and EA::Nimble::getEnv()
    // call [vtable+48] == index 6, so GetEnv MUST live at 6, not 3.
    g_vmTable[4] = reinterpret_cast<void*>(&vmAttachCurrentThread);   // AttachCurrentThread
    g_vmTable[6] = reinterpret_cast<void*>(&vmGetEnv);                // JavaVM::GetEnv
    g_bridgeReady = true;
}

} // namespace

// ---------------------------------------------------------------------------
// The alert pump, started from the PORT's startup instead of from the first
// alert.
//
// WHY THIS EXISTS (measured 2026-10-29).
//
// The Cloudcell HTTP answers are DEFERRED: `http_post` enqueues the work
// with cloudcell_defer() and something has to drain the queue later.  The
// drain used to be the alert-pump thread -- a raw libnx HOST thread, which
// the OS schedules whether or not the guest is making progress -- and it
// was started from alertAnswerPositiveImpl(), i.e. only once the guest had
// raised a DIALOG.
//
// The guest's cloud sync happens BEFORE any dialog.  So on a round where no
// alert is raised before the sync, the thread does not exist yet, the
// deferred answer to POST https://connect-dev-ss.cloudcell.com:443/CC_Sync.php
// sits in the queue with nobody to take it, and the guest waits for it
// forever.  MEASURED: q13 and q15 froze with the guest log at 1.5 MB and
// not one frame rendered, and their logs contain NO line mentioning
// "alert-pump" at all, while q11 -- which reached the race -- has 44 of
// them.  The guest's own HTTP stack was never the problem; the answer was
// sitting in a queue with no drain.
//
// So the pump is started at the PORT's startup, before the guest does
// anything.  It is the same thread, the same 80 ms tick and the same
// cloudcell_pump() call; only its starting point moves earlier, and
// earlier is exactly what this failure needs.
// ---------------------------------------------------------------------------
void startAlertPumpEarly() {
    startAlertPump();
}

// ---------------------------------------------------------------------------
// Exported to the GlyphVector facade
// ---------------------------------------------------------------------------
//
// jni_compat/classes/glyph_vector.cpp is a separate translation unit and
// cannot see this file's anonymous namespace. These three forwarders are the
// whole of what it needs from the bridge: the name behind a class handle, the
// text behind a jstring, and the Font's captured parameters.
//
// The class handle is needed because the port hands out one fake-object pool
// slot per NewObjectV, and the slot's facade has to know it is a GlyphVector
// before the guest reads the ten fields back out of it.
//
// The jstring text is needed because GlyphVector's init and initWithParagraph
// both take a Java String, and on this port there is no ART runtime to hold
// it: the port's own jstring table is the only copy.
//
// The Font parameters are needed because GlyphVector.initWithParagraph() asks
// the Font it is handed for its typeface, its size and its width scale, and
// those only exist in Font.init's arguments.

const char* glyphClassName(uintptr_t handle) {
    return className(handle);
}

const char* glyphStringText(uintptr_t string) {
    return jniStringValue(string);
}

void glyphFontRequest(uintptr_t fontHandle, float* sizePx, float* widthScale,
                      bool* bold, char* path, size_t pathCapacity) {
    fontRequestFor(fontHandle, sizePx, widthScale, bold, path, pathCapacity);
}

// The FakeByteArray record, exported for the Cloudcell HTTP shim.
//
// WHY THIS EXISTS. The request body the guest hands to HttpRequest.init() IS
// one of these records, and the port used to be unable to read it. The
// measurement that settles it is in archive
// 20261021-134632-eden-getinfobool:
//
//     cc-http-init: body=1716 url=https://connect-dev-ss.cloudcell.com:443/CC_Sync.php
//     cc-http-init: body=0    url=https://connect-dev-ss.cloudcell.com:443/time
//
// so the body IS readable, and the /time request genuinely has no body (it is
// a GET-shaped request; the guest's own log calls it "CC: [1] POST request
// [.../time]" but it posts nothing).
//
// WHY THE LENGTH WAS 0 BEFORE. Not the wrong JNI table: the managed methods
// are dispatched with the JNIEnv the GUEST passed
// (jniCallVoidMethodV hands `reinterpret_cast<JNIEnv*>(env)` to the
// dispatcher), and that env's table IS this file's g_jniTable - slot 171 is
// jniGetArrayLength and slot 200 is jniGetByteArrayRegion, both of which
// already go through asByteArray().
//
// The real reason the port could not read the body is that it read it
// through env->GetArrayLength / env->GetByteArrayRegion, which is a detour
// through a table the port does not own the semantics of. The record's layout
// is known here and nowhere else, so it is read HERE, from the record:
//     +0x00  u32   magic 'ARRB'
//     +0x04  i32   length
//     +0x08  i32   capacity
//     +0x10  u8*   data
//
// The length comes from +0x04 and the bytes from the pointer at +0x10, which
// is what the guest's own JNI glue (guest raw 0x1ce37a4: NewByteArray, slot
// 176; 0x1ce37e8: SetByteArrayRegion, slot 208) put there.
bool rr3ByteArrayView(uintptr_t handle, int32_t *outLength,
                      const uint8_t **outData) {
    if (outLength == nullptr || outData == nullptr) {
        return false;
    }
    mutexLock(&g_byteArrayMutex);
    FakeByteArray *array = asByteArrayLocked(handle);
    if (array == nullptr || array->data == nullptr || array->length <= 0) {
        mutexUnlock(&g_byteArrayMutex);
        return false;
    }
    *outLength = array->length;
    *outData = array->data;
    mutexUnlock(&g_byteArrayMutex);
    return true;
}

bool rr3ByteArrayMagic(uintptr_t handle, uint32_t *outMagic) {
    if (outMagic == nullptr) {
        return false;
    }
    mutexLock(&g_byteArrayMutex);
    FakeByteArray *array = asByteArrayLocked(handle);
    if (array != nullptr) {
        *outMagic = array->magic;
        mutexUnlock(&g_byteArrayMutex);
        return true;
    }
    mutexUnlock(&g_byteArrayMutex);
    *outMagic = static_cast<uint32_t>(handle & 0xffffffffu);
    return false;
}

// Externally linked on purpose: rr3_Platform.cpp's platform_show_message is the
// other route to this export and must not carry a second copy of it. It sits
// outside the anonymous namespace for the reason runGuestJniOnLoad below does -
// this is the file's cross-TU surface.
void rr3AlertAnswerPositiveCallback(uintptr_t env, int64_t idPositive,
                                    uintptr_t guestX1) {
    alertAnswerPositiveImpl(env, idPositive, guestX1);
}

// One-shot startup census: how many per-call file-log sites this file has, which
// of them are now capped, and the names. Sits beside the other two startup
// self-tests so a run that later shows no jni-obj lines can be read against
// this line instead of guessed at -- "capped" and "never called" are different
// findings and only one of them is a regression.
void perCallLogSiteCensus() {
    static const char* const kSharedBudgetSites[] = {
        "jni-obj",               // jniCallObjectMethodV
        "jni-static-obj",        // jniCallStaticObjectMethodV
        "jni-void",              // jniCallVoidMethodV
        "NewByteArray",          // jniNewByteArray
        "load-texture",          // makeTextureInfoHandle
        "load-texture-png",      // makeTextureInfoFromPng
        "load-texture-badpng",   // makeTextureInfoFromPng failure
        "load-texture-noargs",   // loadTextureFromMemoryArgs failure
        "load-texture-badarray", // loadTextureFromMemoryArgs failure
    };
    constexpr size_t kSharedCount =
        sizeof(kSharedBudgetSites) / sizeof(kSharedBudgetSites[0]);
    // Already bounded before this change, by their own per-site counters, and
    // listed so the reported total is the whole per-call file-write surface
    // rather than only the part that was unguarded.
    static const char* const kOwnCapSites[] = {
        "gate-static-void",  // jniCallStaticVoidMethodV, kGateMaxLines
        "gate-obj-bool",     // jniCallBooleanMethodV, kGateMaxLines
        "gate-obj-int",      // jniCallIntMethodV, kGateMaxLines
        "gate-static-bool",  // jniCallStaticBooleanMethodV, kGateMaxLines
        "gate-static-int",   // jniCallStaticIntMethodV, kGateMaxLines
        "gate-show-message", // gateTraceShowMessage, kGateMaxLines
        "gate-void",         // jniCallVoidMethodV name filter, ungated but
                             // only reachable for three splash/dialog names
    };
    constexpr size_t kOwnCapCount =
        sizeof(kOwnCapSites) / sizeof(kOwnCapSites[0]);

    char names[384];
    size_t used = 0;
    for (size_t index = 0; index < kSharedCount; ++index) {
        const char* name = kSharedBudgetSites[index];
        const size_t length = rawStrlen(name);
        if (used + length + 2 >= sizeof(names)) {
            break;
        }
        if (index != 0) {
            names[used++] = ',';
        }
        for (size_t i = 0; i < length; ++i) {
            names[used + i] = name[i];
        }
        used += length;
    }
    names[used] = '\0';

    char details[640];
    __builtin_snprintf(
        details, sizeof(details),
        "per_call_sites=%u shared_budget=%u own_cap_sites=%u own_cap_each=%u "
        "shared_capped_sites=[%s] suppressed_total reported in "
        "phase=per-call-log-cap / per-call-log-suppressed",
        (unsigned)kSharedCount, kPerCallLogBudget, (unsigned)kOwnCapCount,
        kGateMaxLines, names);
    guestViewWideLog("jni-per-call-log-sites", kSharedCount, kPerCallLogBudget,
                     details);
}

namespace {

// Raise RR3's built-in streaming decompression buffer override (libRealRacing3.so
// GOT 0x1F70AB0 -> .bss int32_t at 0x1FB517C, read by 0x13FB9E0) to RR3's own
// official high-RAM tier value (0x1400000 = 20 MiB, matching 0xD00750).
// Without this, RR3 falls back to 3,072,000 B (3 MiB) and fails decompression on
// 1,850+ HD assets (5.59 MiB 2024 F1 liveries like Red Bull RB20 #11, 11.18 MiB
// 4K WRC/GT3 masks, 5.59 MiB Monaco/Richmond track textures, 16.74 MiB GUI atlases).
void applyGuestStreamingBufferFloor() {
    constexpr uintptr_t kStreamingBufGotElfVa = 0x1F70AB0ULL;
    constexpr uintptr_t kStreamingBufVarElfVa = 0x1FB517CULL;
    constexpr int32_t kStreamingBufTargetBytes = 0x1400000;  // 20 MiB

    const uintptr_t bias = resolveMainImageLoadBias();
    if (bias == 0) {
        return;
    }
    auto queryPerm = [](uintptr_t addr, size_t len, u32 reqPerm) -> bool {
        if (addr == 0 || len == 0) return false;
        MemoryInfo info{};
        u32 pageInfo = 0;
        if (R_FAILED(svcQueryMemory(&info, &pageInfo, addr))) return false;
        if (info.type == MemType_Unmapped) return false;
        if ((info.perm & reqPerm) != reqPerm) return false;
        return (addr + len) <= (info.addr + info.size);
    };

    const uintptr_t gotAddr = bias + kStreamingBufGotElfVa;
    if (!queryPerm(gotAddr, sizeof(uintptr_t), Perm_R)) {
        return;
    }
    const uintptr_t varAddr = *reinterpret_cast<const uintptr_t*>(gotAddr);
    if (varAddr != bias + kStreamingBufVarElfVa) {
        char diag[160];
        std::snprintf(diag, sizeof(diag),
                      "skip=got-mismatch got=0x%llx expect=0x%llx",
                      static_cast<unsigned long long>(varAddr),
                      static_cast<unsigned long long>(bias + kStreamingBufVarElfVa));
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "streaming-buffer-cap", 0, 0, diag);
        return;
    }
    if (!queryPerm(varAddr, sizeof(int32_t), Perm_Rw)) {
        return;
    }
    int32_t* pCap = reinterpret_cast<int32_t*>(varAddr);
    const int32_t prev = *pCap;
    if (prev < kStreamingBufTargetBytes) {
        *pCap = kStreamingBufTargetBytes;
    }
    char diag[128];
    std::snprintf(diag, sizeof(diag), "prev=%d new=%d got=0x%llx",
                  static_cast<int>(prev), static_cast<int>(*pCap),
                  static_cast<unsigned long long>(varAddr));
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "streaming-buffer-cap",
                        static_cast<unsigned long long>(*pCap),
                        static_cast<unsigned long long>(prev), diag);
}

}  // namespace

GuestJniOnLoadProbe runGuestJniOnLoad(const char* progressPath) {
    GuestJniOnLoadProbe probe{};
    probe.attempted = true;
    ensureInitialized();
    // Apply the 20 MiB streaming decompression buffer floor before JNI_OnLoad
    // or any guest asset loader allocates the singleton streaming buffer.
    applyGuestStreamingBufferFloor();
    // First guest-facing entry point of the run, and the first point at which
    // the loader has mapped the guest images, so it is where the alert-answer
    // export can be checked for real. One line, guarded, and it happens before
    // the TLS scope below goes in.
    alertCallbackExportSelfTest();
    // Same moment, same cost class, wider net: the count for the layer the alert
    // callback is one member of. Ordered after it so the specific answer is the
    // first thing in the log.
    cloudcellNativesResolveSelfTest();
    // And the per-call file-log census, so a later "no jni-obj lines in the
    // log" is attributable to the cap rather than to the guest never calling.
    perCallLogSiteCensus();

    // Android's loader calls JNI_OnLoad(JavaVM*, void* reserved) on each guest
    // library at load time; that is where EA::Nimble caches the JavaVM pointer
    // its getEnv() (reached from main ctor #157) later dereferences. Without
    // this the cached pointer is null and the ctor faults on `ldr x8,[x0]`.
    constexpr size_t kMaxOnLoad = 8;
    uintptr_t targets[kMaxOnLoad]{};
    const size_t found = collectGuestExports("JNI_OnLoad", targets, kMaxOnLoad);
    probe.imagesFound = static_cast<uint32_t>(found);
    if (found == 0) {
        probe.failureCode = 1;  // no guest image exports JNI_OnLoad
        return probe;
    }

    GuestTlsScope tlsScope;
    if (!tlsScope.active()) {
        probe.failureCode = 2;  // could not install guest TLS
        return probe;
    }

    for (size_t index = 0; index < found; ++index) {
        if (progressPath != nullptr) {
            writeGuestBootProgress(progressPath, "JNI_OnLoad",
                                   static_cast<unsigned long long>(index),
                                   static_cast<unsigned long long>(targets[index]));
        }
        // JNI_OnLoad receives the JavaVM handle (&g_vmVtable) and a reserved
        // arg (null on Android); it returns the required JNI version.
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
            "jniOnLoad-call", index, targets[index]);
        const uintptr_t version =
            reinterpret_cast<uintptr_t (*)(void*, void*)>(targets[index])(
                &g_vmVtable, nullptr);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
            "jniOnLoad-ret", index, version);
        probe.lastVersion = static_cast<uint32_t>(version);
        ++probe.imagesCalled;
    }
    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "JNI_OnLoad-complete",
                               static_cast<unsigned long long>(found), 0);
    }
    probe.onLoad = snapshotJniHistogram();
    probe.completed = true;
    return probe;
}

GuestEntryProbe runGuestEntryProbe(const char* progressPath) {
    GuestEntryProbe probe{};
    probe.attempted = true;
    ensureInitialized();

    // All targets must resolve before the guest TLS scope goes in; a missed
    // symbol is a host-side fix, not something a crash report would help with.
    const uintptr_t createTarget =
        resolveMainImageExport("Java_com_firemint_realracing_MainActivity_onCreateJNI");
    if (createTarget == 0) {
        probe.failureCode = 1;  // onCreateJNI export not found in main image
        return probe;
    }
    probe.resolved = true;
    const uintptr_t startTarget =
        resolveMainImageExport("Java_com_firemint_realracing_MainActivity_onStartJNI");
    if (startTarget == 0) {
        probe.failureCode = 3;  // onStartJNI export missing
        return probe;
    }
    probe.startResolved = true;
    const uintptr_t resumeTarget =
        resolveMainImageExport("Java_com_firemint_realracing_MainActivity_onResumeJNI");
    if (resumeTarget == 0) {
        probe.failureCode = 4;  // onResumeJNI export missing
        return probe;
    }
    probe.resumeResolved = true;

    const JniSlotHistogram before = snapshotJniHistogram();

    GuestTlsScope tlsScope;
    if (!tlsScope.active()) {
        probe.failureCode = 2;  // could not install guest TLS
        return probe;
    }

    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "onCreateJNI", 0,
                               static_cast<unsigned long long>(createTarget));
    }
    probe.called = true;
    reinterpret_cast<void (*)(void*, void*)>(createTarget)(
        &g_jniVtable, &g_fakeActivityObject);
    probe.returned = true;
    g_gameState = 1;
    const JniSlotHistogram afterCreate = snapshotJniHistogram();

    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "onStartJNI", 0,
                               static_cast<unsigned long long>(startTarget));
    }
    probe.startCalled = true;
    reinterpret_cast<void (*)(void*, void*)>(startTarget)(
        &g_jniVtable, &g_fakeActivityObject);
    probe.startReturned = true;
    g_gameState = 2;
    const JniSlotHistogram afterStart = snapshotJniHistogram();

    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "onResumeJNI", 0,
                               static_cast<unsigned long long>(resumeTarget));
    }
    probe.resumeCalled = true;
    reinterpret_cast<void (*)(void*, void*)>(resumeTarget)(
        &g_jniVtable, &g_fakeActivityObject);
    probe.resumeReturned = true;
    g_gameState = 3;
    const JniSlotHistogram afterResume = snapshotJniHistogram();

    probe.onCreate = diffJniHistogram(afterCreate, before);
    probe.start = diffJniHistogram(afterStart, afterCreate);
    probe.resume = diffJniHistogram(afterResume, afterStart);
    return probe;
}

JniSlotHistogram captureJniHistogram() {
    ensureInitialized();
    // The JNI phase boundary guest_view_probe.cpp already snapshots at
    // (onViewCreated / onViewChanged / onViewRender). Reusing it is why there
    // is no new timer for the suppressed-write total: three calls a run, and
    // perCallLogReport self-gates on a doubling, so this costs one relaxed load
    // and one compare per snapshot and writes a line only as the total grows.
    perCallLogReport("jni-phase");
    return snapshotJniHistogram();
}

void* guestJniEnvironment() {
    ensureInitialized();
    return &g_jniVtable;
}

// The bindings the guest registered with RegisterNatives.
//
// Exposed outside the anonymous namespace because the Java side of a bound
// class lives in its own file (jni_compat/classes/csdk_eventbus.cpp) and has
// to reach the guest's own function pointers through it.
//
// The table is not locked. It is written by the guest's own thread inside
// RegisterNatives and read by the Java-side thread afterwards, and the
// Java-side thread is only started once the registration has landed, so the
// write happens-before the read.
const JniNativeBinding* findJniNativeBinding(const char* className,
                                              const char* name) {
    if (className == nullptr || name == nullptr) {
        return nullptr;
    }
    mutexLock(&g_jniNativeBindingsMutex);
    const JniNativeBinding* found = nullptr;
    for (size_t index = 0; index < g_jniNativeBindingCount; ++index) {
        const JniNativeBinding& binding = g_jniNativeBindings[index];
        if (rawEquals(binding.className, className) &&
            rawEquals(binding.name, name)) {
            found = &binding;
            break;
        }
    }
    mutexUnlock(&g_jniNativeBindingsMutex);
    return found;
}

void* guestActivityObject() {
    ensureInitialized();
    return &g_fakeActivityObject;
}

JniSlotHistogram diffJniHistograms(const JniSlotHistogram& after,
                                   const JniSlotHistogram& before) {
    return diffJniHistogram(after, before);
}

void* guestNewJniStringUtf(const char* text) {
    return reinterpret_cast<void*>(makeJniString(text != nullptr ? text : ""));
}

} // namespace rr3

// ---- the response-header facade's side of the port ----------------------
//
// The guest's native headerCallback (Java_com_firemonkeys_cloudcellapi_
// HttpRequest_headerCallback, guest raw 0x1ce4348) walks the java.util.Map
// the port hands it, using "keySet", "iterator", "hasNext", "next", "get"
// and "size", and fills the guest's own header map at worker+0x180. The
// guest's ServerTimeManager then reads the server time out of THAT map
// (guest raw 0x1cef8a4 looks the key "X-Request-Start" up in it and
// strtod's the value).
//
// The port answers those calls by name plus the receiver, so the three
// helpers the facade needs - the object pool, the class table and the string
// table - have to be reachable from outside this file's namespaces. These
// three wrappers are that surface, and nothing else.
//
// They are outside namespace rr3 on purpose: the facade lives in
// jni_compat/classes/cc_http_request.cpp and names them as
// ccheaders::allocObject and friends, so they have to be at global scope.
namespace ccheaders {

uintptr_t allocObject(uintptr_t classHandle) { return rr3::newFakeObject(classHandle); }
uintptr_t classHandle(const char* name) { return rr3::classHandleFor(name); }
uintptr_t makeString(const char* value) { return rr3::makeJniString(value); }

} // namespace ccheaders
