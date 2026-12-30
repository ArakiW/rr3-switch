#include "rr3/guest_view_trace.hpp"

#include "rr3/gfx_backend.hpp"
#include "rr3/gfx_text_probe.hpp"
#include "rr3/guest_filesystem.hpp"
#include "rr3/guest_frame_probe.hpp"
#include "rr3/guest_teardown_repair.hpp"
#include "rr3/live_dash_hud.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/timetrial_mode.hpp"

#include <EGL/egl.h>
#include <switch.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace rr3 {
namespace {

const char* g_progressPath = nullptr;
// Content-independent quota for guest __android_log_print lines that no filter
// predicate would keep. Rationale and the resulting bound are stated at
// guestViewNoteAndroidLog.
//
// RAISED 200 -> 4000, 2026-10-04, because the cap was a measurement limit, not
// a safety limit. 200 was set when the guest never got past the splash, to keep
// the archived run's 570-line log from growing much; the guest now renders its
// splash and keeps going, and the quota is spent long before it stops. The
// archived runs prove the truncation is real and not theoretical -- they carry
//   phase=guest-log-drop ordinal=1..4 cap=200 reason=quota_spent
// which is this file correctly reporting that it threw away guest lines, and
// the lines it throws away are the ones the guest prints AFTER it goes quiet,
// i.e. the exact evidence for the open question. 4000 lines is ~600 KB of
// guest-view.log, which the archive already handles for the eden_log tail.
constexpr unsigned kAndroidLogAnyBudget = 4000;
// Worker faults use exception capture; only the probe thread owns this breadcrumb stream.
thread_local bool g_enabled = false;
bool g_checkpointInProgress = false;
unsigned int g_lastStage = 0;
uint64_t g_seenStages = 0;
uintptr_t g_traceTpidrEl0 = 0;
uint64_t g_traceCanary = 0;
bool g_traceCanaryReadable = false;
unsigned int g_vectorGrowth240Calls = 0;
unsigned int g_vectorStorage40Calls = 0;
bool g_postStage30MemcpyReturned = false;
bool g_postStage30FreeTraced = false;
// Unconditional tracker for currently bound 2D texture (used by live_dash_hud
// even when g_glStatsEnabled is false).
GLuint g_liveBound2DTex = 0;
GLuint g_liveGuestProgram = 0;
GLuint g_lastActiveDrawFbo = 0;
uint32_t g_liveViewportW = 0;
uint32_t g_liveViewportH = 0;
bool g_captureSceneDepth = false;
bool g_captureCockpitMask = false;
bool g_sceneCaptureArmed = false;
GLuint g_sceneCaptureFbo = 0;
int g_sceneCaptureW = 0;
int g_sceneCaptureH = 0;
unsigned g_sceneCarDraws = 0;
unsigned g_sceneInteriorDraws = 0;
unsigned g_sceneWorldDraws = 0;
unsigned g_sceneGeneric3dDraws = 0;
bool g_sceneCockpitBlitted = false;
bool g_sceneCockpitExtMerged = false;
bool g_sceneFinalBlitted = false;
GLuint g_liveDepthFbo = 0;
GLuint g_liveDepthTex = 0;
int g_liveDepthW = 0;
int g_liveDepthH = 0;
GLuint g_cockpitDepthFbo = 0;
GLuint g_cockpitDepthTex = 0;
int g_cockpitDepthW = 0;
int g_cockpitDepthH = 0;
GLuint g_cockpitMaskProg = 0;
GLuint g_cockpitMaskVbo = 0;
GLint g_cockpitMaskLocZ = -1;
GLint g_cockpitMaskLocA = -1;
GLuint g_cockpitMergeProg = 0;
GLint g_cockpitMergeLocTex = -1;
bool g_loggedSceneDepthBlit = false;
bool g_loggedCockpitDepthBlit = false;

// ---------------------------------------------------------------------------
// Deallocation-sequence observer.
//
// The container-teardown loop in the guest is a REVERSE walk, 0x30 per step,
// whose exit test is plain pointer equality:
//     0xcd2abc  cmp  x20, x23      ; begin vs current
//     0xcd2ac4  b.eq #0xcd2b00      ; equal -> done
//     0xcd2ad4  sub  x23, x21, #0x30
// with no modulo guard anywhere. If (end - begin) is not a multiple of 0x30 --
// and the runtime reads say it is 0x25A77C, i.e. remainder 0x1c -- then the
// pointer can NEVER equal begin, so the loop never exits and walks down
// through memory calling operator delete until it faults.
//
// This observer exists to make that visible WITHOUT touching any allocator
// path and WITHOUT patching guest .text. It watches only the POINTER SEQUENCE
// handed to free(): a legitimate teardown frees a bounded, scattered set; the
// runaway loop frees a long run with a CONSTANT STRIDE, going down. That
// difference is the proof, and it comes from the pointer values alone.
//
// Deliberately on `free` and not on `_ZdlPv`: free is already shimmed and
// already forwards to the same std::free the guest allocator uses, so this adds
// no heap risk and no new row to the frozen symbol table. A `_ZdlPv` shim
// would have to forward to libc++'s operator delete to stay heap-correct, and
// whether it preserves the caller's x29 depends on whether libc++'s operator
// delete establishes a frame of its own -- unknowable without testing, and
// therefore strictly worse evidence than the stride.
// ---------------------------------------------------------------------------
std::atomic<uintptr_t> g_freeSeqLast{0};
std::atomic<uintptr_t> g_freeSeqStride{0};
std::atomic<uintptr_t> g_freeSeqRun{0};
std::atomic<uintptr_t> g_freeSeqTotal{0};
std::atomic<uintptr_t> g_freeSeqLongestRun{0};
std::atomic<uintptr_t> g_freeSeqLongestStride{0};
uintptr_t g_second40Caller = 0;
uintptr_t g_copyCaller = 0;
uintptr_t g_copyDestination = 0;
uintptr_t g_copySource = 0;size_t g_copyLength = 0;
uintptr_t g_freeCaller = 0;
uintptr_t g_freeAddress = 0;
uintptr_t g_glCaller = 0;
GLuint g_glObject = 0;
// Host-owned texture used only by the positive-GL fallback test quad.
GLuint g_hostFallbackTex = 0;
// Host fullscreen-quad draw after guest Render when the guest issued no
// indexed draws — independent of the guest vertex layout.
GLuint g_hostQuadProgram = 0;
GLuint g_hostQuadVbo = 0;
bool g_hostQuadReady = false;

void ensureHostFallbackTexture() {
    if (g_hostFallbackTex != 0) {
        return;
    }
    ::glGenTextures(1, &g_hostFallbackTex);
    if (g_hostFallbackTex == 0) {
        return;
    }
    ::glBindTexture(GL_TEXTURE_2D, g_hostFallbackTex);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    constexpr int kN = 16;
    static unsigned char pixels[kN * kN * 4];
    for (int y = 0; y < kN; ++y) {
        for (int x = 0; x < kN; ++x) {
            const bool dark = ((x / 2) + (y / 2)) % 2 == 0;
            unsigned char* p = &pixels[(y * kN + x) * 4];
            // Large magenta / black blocks — unmistakable vs Mesa cyan checker.
            p[0] = dark ? 0 : 255;
            p[1] = dark ? 0 : 0;
            p[2] = dark ? 0 : 255;
            p[3] = 255;
        }
    }
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kN, kN, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, pixels);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "host-fallback-tex",
                        static_cast<unsigned long long>(g_hostFallbackTex),
                        static_cast<unsigned long long>(kN));
}

bool ensureHostQuadPipeline() {
    if (g_hostQuadReady) {
        return true;
    }
    ensureHostFallbackTexture();
    if (g_hostFallbackTex == 0) {
        return false;
    }
    const GLchar* vs =
        "attribute vec2 aPos;\n"
        "attribute vec2 aUV;\n"
        "varying vec2 vUV;\n"
        "void main(){ vUV=aUV; gl_Position=vec4(aPos,0.0,1.0); }\n";
    const GLchar* fs =
        "precision mediump float;\n"
        "varying vec2 vUV;\n"
        "uniform sampler2D uTex;\n"
        "void main(){ gl_FragColor=texture2D(uTex,vUV); }\n";
    const GLuint vsh = ::glCreateShader(GL_VERTEX_SHADER);
    const GLuint fsh = ::glCreateShader(GL_FRAGMENT_SHADER);
    ::glShaderSource(vsh, 1, &vs, nullptr);
    ::glCompileShader(vsh);
    ::glShaderSource(fsh, 1, &fs, nullptr);
    ::glCompileShader(fsh);
    g_hostQuadProgram = ::glCreateProgram();
    ::glAttachShader(g_hostQuadProgram, vsh);
    ::glAttachShader(g_hostQuadProgram, fsh);
    ::glBindAttribLocation(g_hostQuadProgram, 0, "aPos");
    ::glBindAttribLocation(g_hostQuadProgram, 1, "aUV");
    ::glLinkProgram(g_hostQuadProgram);
    ::glDeleteShader(vsh);
    ::glDeleteShader(fsh);
    // pos.xy, uv.xy — fullscreen triangle-strip quad
    static const float kVerts[] = {
        -1.f, -1.f, 0.f, 1.f,
         1.f, -1.f, 1.f, 1.f,
        -1.f,  1.f, 0.f, 0.f,
         1.f,  1.f, 1.f, 0.f,
    };
    ::glGenBuffers(1, &g_hostQuadVbo);
    ::glBindBuffer(GL_ARRAY_BUFFER, g_hostQuadVbo);
    ::glBufferData(GL_ARRAY_BUFFER, sizeof(kVerts), kVerts, GL_STATIC_DRAW);
    g_hostQuadReady = g_hostQuadProgram != 0 && g_hostQuadVbo != 0;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "host-quad-ready",
                        static_cast<unsigned long long>(g_hostQuadProgram),
                        static_cast<unsigned long long>(g_hostQuadVbo));
    return g_hostQuadReady;
}

uintptr_t readTpidrEl0() {
    uintptr_t value{};
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(value));
    return value;
}

uint64_t readGuestCanary(uintptr_t tpidrEl0) {
    if (tpidrEl0 == 0) {
        return 0;
    }
    return *reinterpret_cast<volatile const uint64_t*>(tpidrEl0 + 0x28);
}

const char* glStringName(GLenum name) {
    switch (name) {
        case GL_VERSION: return "version";
        case GL_VENDOR: return "vendor";
        case GL_RENDERER: return "renderer";
        case GL_EXTENSIONS: return "extensions";
        default: return nullptr;
    }
}

unsigned int stageFor(GLenum name, bool returned) {
    const unsigned int base = name == GL_VERSION ? 1U
        : name == GL_VENDOR ? 3U
        : name == GL_RENDERER ? 5U
        : 7U;
    return base + (returned ? 1U : 0U);
}

// THE CONTEXT-LESS GL CALL COUNTER.
//
// It is declared HERE, above checkpointPhase(), because the count has to ride
// along with every progress checkpoint: the summary line written at the end
// of the run is useless for the case this instrument exists for, because the
// device froze INSIDE onViewChangedJNI and never reached that line.  The
// progress file's LAST LINE is the only thing that survives a freeze.
std::atomic<uint32_t> g_glNoContextCount{0};
std::atomic<uint32_t> g_glNoContextRecorded{0};
std::atomic<bool> g_glNoContextBudgetSpent{false};
// The thread that owns the EGL context, so that a call from anywhere else is
// recognisable as "a call from a thread the context is not on".
std::atomic<uint32_t> g_glContextOwnerHandle{0};

void checkpointPhase(const char* phase, unsigned int stage,
                     unsigned long long target, bool durable = true) {
    if (phase == nullptr || g_progressPath == nullptr ||
        g_checkpointInProgress) {
        return;
    }
    g_lastStage = stage;
    g_seenStages |= 1ULL << stage;
    g_checkpointInProgress = true;
    char details[384]{};
    if (stage >= 30) {
        __builtin_snprintf(details, sizeof(details),
            "trace=callers-v1 malloc40_caller=%016llx copy_caller=%016llx "
            "dst=%016llx src=%016llx len=%llx free_caller=%016llx ptr=%016llx"
            " gltrace=shader-v1 gl_caller=%016llx gl_object=%x"
            " gl_no_ctx_calls=%u gl_no_ctx_recorded=%u",
            static_cast<unsigned long long>(g_second40Caller),
            static_cast<unsigned long long>(g_copyCaller),
            static_cast<unsigned long long>(g_copyDestination),
            static_cast<unsigned long long>(g_copySource),
            static_cast<unsigned long long>(g_copyLength),
            static_cast<unsigned long long>(g_freeCaller),
            static_cast<unsigned long long>(g_freeAddress),
            static_cast<unsigned long long>(g_glCaller), g_glObject,
            g_glNoContextCount.load(std::memory_order_relaxed),
            g_glNoContextRecorded.load(std::memory_order_relaxed));
    } else {
        // THE COUNT RIDES ALONG WITH EVERY CHECKPOINT, not only with the
        // stage>=30 ones.  The progress file keeps ONE line and overwrites it,
        // so the line that survives a freeze is whichever checkpoint ran
        // last -- and if the count were only on the stage>=30 checkpoints, a
        // freeze before the first of those would leave a line with no count
        // on it, which is exactly the case where the number is wanted.
        __builtin_snprintf(details, sizeof(details),
            "gl_no_ctx_calls=%u gl_no_ctx_recorded=%u",
            g_glNoContextCount.load(std::memory_order_relaxed),
            g_glNoContextRecorded.load(std::memory_order_relaxed));
    }
    // Only the blocked-wait breadcrumb passes durable=false: it is the one
    // progress write that repeats on a guest-blocking timer, and it must not
    // pay for the whole-card fsync that the durable stage checkpoints need.
    if (durable) {
        writeGuestBootProgress(g_progressPath, phase, stage, target, details);
    } else {
        writeGuestBootProgressNoSync(g_progressPath, phase, stage, target, details);
    }
    g_checkpointInProgress = false;
}

void checkpoint(GLenum name, bool returned) {
    const char* kind = glStringName(name);
    if (kind == nullptr || g_progressPath == nullptr) {
        return;
    }
    const unsigned int stage = stageFor(name, returned);
    char phase[64]{};
    const int written = __builtin_snprintf(
        phase, sizeof(phase), "view-gl-%s-%s", kind,
        returned ? "return" : "enter");
    if (written > 0 && static_cast<unsigned int>(written) < sizeof(phase)) {
        checkpointPhase(phase, stage, 0);
    }
}

const char* allocationKind(size_t size, unsigned int occurrence) {
    switch (size) {
        case 0x2800: return "2800";
        case 0x3e38: return "3e38";
        case 0x478: return "478";
        case 0x240: return occurrence == 1 ? "240-first" : nullptr;
        case 0x130: return "130";
        case 0x40: return occurrence == 1 ? "40-first"
            : occurrence == 2 ? "40-second" : nullptr;
        default: return nullptr;
    }
}

unsigned int allocationStage(size_t size, unsigned int occurrence,
                             bool returned) {
    const unsigned int base = size == 0x2800 ? 9U
        : size == 0x3e38 ? 11U
        : size == 0x478 ? 19U
        : size == 0x240 ? 23U
        : size == 0x130 ? 25U
        : size == 0x40 ? (occurrence == 1 ? 27U : 29U)
        : 0U;
    return base + (returned ? 1U : 0U);
}

const char* memsetKind(size_t length) {
    switch (length) {
        case 0x1550: return "1550";
        case 0x320: return "320";
        case 0xe98: return "e98";
        case 0xc01: return "c01";
        default: return nullptr;
    }
}

unsigned int memsetStage(size_t length, bool returned) {
    const unsigned int base = length == 0x1550 ? 13U
        : length == 0x320 ? 15U
        : length == 0xe98 ? 17U
        : 21U;
    return base + (returned ? 1U : 0U);
}

// ---------------------------------------------------------------------------
// A GL CALL FROM A THREAD WITH NO EGL CONTEXT.
//
// MEASURED 2026-11-09 on the console: the whole system froze solid about
// 2.8 minutes into the port's life.  The guest had started, it had created
// seven framebuffers (all GL_FRAMEBUFFER_COMPLETE), it had NOT rendered a
// single frame, and it died inside its own onViewChangedJNI with the
// progress file's last line reading "view-sync-blocked-cond-wait".  The last
// GL thing the tracer saw was a shader program.
//
// THE BLIND SPOT THIS CLOSES.  `g_enabled` above is thread_local, and it is
// only turned on by the thread that calls enableGuestViewGlTrace() -- the
// main thread.  So every GL call a guest WORKER thread makes is invisible:
// the tracers take their early-out and forward straight to the driver.
//
// WHY THAT MATTERS ON HARDWARE AND NOT ON THE EMULATOR.  The port makes the
// EGL context current ON THE MAIN THREAD ONLY, and EGL binds a context to
// one thread at a time, so a guest worker thread has NO current context.
// On the emulator's software Mesa a context-less GL call is a harmless
// no-op; on the real NVN driver it reaches driver internals with no
// dispatch table, and a wedged NVN channel takes the compositor -- and
// therefore the whole console -- with it.  The emulator cannot show this,
// because the emulator never has the problem.
//
// SO THIS IS A NARROW OBSERVER, NOT A GLOBAL TRACE.  Making g_enabled
// global would turn on the existing checkpoint writer (an fsync per
// checkpoint) on every worker thread, and this project has already
// measured that a diagnostic which becomes the loudest thing in the system
// is a second outage: 2026-11-09's own fix grew the guest log to 186 MB
// in four minutes before it was given a total budget.
//
// What this does instead: a boolean check (is there a current context?) and,
// only when the answer is NO, one bounded record and one log line.  The
// line is written BEFORE the real GL call, so if that call is what wedges
// the GPU, the evidence is already on the card.
// ---------------------------------------------------------------------------
constexpr size_t kGlNoContextRecords = 32;

struct GlNoContextRecord {
    uint32_t threadHandle{};
    uintptr_t callerPc{};
    uintptr_t eglContext{};
    const char* fn{};
};

GlNoContextRecord g_glNoContextRecords[kGlNoContextRecords];
std::atomic<uint32_t> g_glNoContextRecordIndex{0};

// THE OBSERVER.  Called from the GL tracers BEFORE the real call.
void noteGlCallWithoutContext(const char* fn, uintptr_t callerPc) {
    // Fast path: the EGL context owner thread always holds the current context
    // during rendering; avoid calling Mesa's eglGetCurrentContext() on every
    // single GL draw/state call (tens of thousands per second).
    static thread_local uint32_t s_selfHandle = 0;
    if (s_selfHandle == 0) {
        s_selfHandle = threadGetCurHandle();
    }
    const uint32_t ownerHandle = g_glContextOwnerHandle.load(std::memory_order_relaxed);
    if (ownerHandle != 0 && s_selfHandle == ownerHandle) {
        return;
    }
    static thread_local bool s_inObserver = false;
    if (s_inObserver) {
        return;
    }
    // The check has to be cheap: it runs on every traced GL call.
    // When eglMakeCurrent moves the context to a worker render thread, latch
    // the new owner handle so subsequent calls take the fast path above.
    if (::eglGetCurrentContext() != EGL_NO_CONTEXT) {
        g_glContextOwnerHandle.store(s_selfHandle, std::memory_order_relaxed);
        return;
    }
    s_inObserver = true;

    const uint32_t seen = g_glNoContextCount.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t slot = g_glNoContextRecordIndex.fetch_add(1, std::memory_order_relaxed);
    if (slot >= kGlNoContextRecords) {
        if (!g_glNoContextBudgetSpent.exchange(true, std::memory_order_relaxed)) {
            char details[160];
            __builtin_snprintf(details, sizeof(details),
                               "budget=%u calls=%u "
                               "note=the_observer_stopped_recording_but_the_calls_continue",
                               static_cast<unsigned>(kGlNoContextRecords), seen);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "gl-no-context-budget", 0, seen, details);
        }
        s_inObserver = false;
        return;
    }

    g_glNoContextRecords[slot].threadHandle = threadGetCurHandle();
    g_glNoContextRecords[slot].callerPc = callerPc;
    g_glNoContextRecords[slot].eglContext = 0;
    g_glNoContextRecords[slot].fn = fn;
    g_glNoContextRecorded.fetch_add(1, std::memory_order_relaxed);

    const uint32_t owner = g_glContextOwnerHandle.load(std::memory_order_relaxed);
    const uint32_t self = threadGetCurHandle();
    char details[256];
    __builtin_snprintf(details, sizeof(details),
                       "fn=%s caller_pc=0x%llx egl_ctx=0x%llx thread=0x%x "
                       "context_owner_thread=0x%x is_owner=%d calls=%u",
                       fn != nullptr ? fn : "?",
                       (unsigned long long)callerPc,
                       (unsigned long long)0,
                       self, owner,
                       (owner != 0 && owner == self) ? 1 : 0, seen);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "gl-no-context", seen, self, details);
    s_inObserver = false;
}

} // namespace

// THE TWO PUBLIC READ-OUTS.  They live OUTSIDE the anonymous namespace on
// purpose: the caller is in another translation unit
// (guest_view_probe.cpp), so they need external linkage.
//
// They are written so that a count of ZERO is a fact, not an absence: the
// caller prints the number every run, so "the guest made no context-less GL
// call" and "the observer never ran" cannot be mistaken for each other.
uint32_t guestViewGlNoContextCount() {
    return g_glNoContextCount.load(std::memory_order_relaxed);
}

uint32_t guestViewGlNoContextRecorded() {
    return g_glNoContextRecorded.load(std::memory_order_relaxed);
}

void guestViewSetGlContextOwner(uint32_t threadHandle) {
    g_glContextOwnerHandle.store(threadHandle, std::memory_order_relaxed);
}

void hostDrawMagentaQuad() {
    if (!ensureHostQuadPipeline()) {
        return;
    }
    ::glDisable(GL_DEPTH_TEST);
    ::glDisable(GL_CULL_FACE);
    ::glDisable(GL_SCISSOR_TEST);
    ::glDisable(GL_BLEND);
    ::glUseProgram(g_hostQuadProgram);
    ::glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_2D, g_hostFallbackTex);
    const GLint texLoc = ::glGetUniformLocation(g_hostQuadProgram, "uTex");
    if (texLoc >= 0) {
        ::glUniform1i(texLoc, 0);
    }
    ::glBindBuffer(GL_ARRAY_BUFFER, g_hostQuadVbo);
    ::glEnableVertexAttribArray(0);
    ::glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, nullptr);
    ::glEnableVertexAttribArray(1);
    ::glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16,
                            reinterpret_cast<const void*>(8));
    ::glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    static unsigned s_hostDraws = 0;
    if (s_hostDraws < 4) {
        ++s_hostDraws;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "host-draw-quad", s_hostDraws,
                            static_cast<unsigned long long>(g_hostFallbackTex));
    }
}

bool g_glStatsEnabled = false;
GuestViewGlStats g_glStats{};

// ---------------------------------------------------------------------------
// GL Failure Budget and Diagnostics.
//
// MEASURED: Per-call logging in the render loop severely penalizes frame rate.
// The failure diagnostics for guest shaders and texture uploads are therefore:
//   1. COMPLETELY SILENT on success (no log line for successful compiles or uploads).
//   2. Logged ONLY on failure (non-zero compile/link error, glGetError != NO_ERROR).
//   3. Strictly rate-limited to a per-process budget of 32 lines. Once the budget
//      is exhausted, a single warning line is emitted and no further disk I/O occurs.
// ---------------------------------------------------------------------------
constexpr uint32_t kGlFailureLogBudget = 32;
static std::atomic<uint32_t> g_glFailureLogCount{0};
static std::atomic<bool> g_glFailureBudgetSpent{false};
static std::atomic<GLuint> g_guestErrorTextureId{0};
static std::atomic<uint32_t> g_guestErrorTexBinds{0};

static void reportGlFailure(const char* tag, unsigned long long ordinal,
                            unsigned long long target, const char* details) {
    uint32_t count = g_glFailureLogCount.fetch_add(1, std::memory_order_relaxed);
    if (count < kGlFailureLogBudget) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            tag, ordinal, target, details);
        if (count + 1 == kGlFailureLogBudget) {
            g_glFailureBudgetSpent.store(true, std::memory_order_relaxed);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "gl-fail-budget", kGlFailureLogBudget, 0,
                                "maximum GL failure log budget reached; suppressing further lines");
        }
    }
}

static Mutex g_progCacheMutex = 0;

struct TrackedShaderEntry {
    GLuint shader;
    GLuint program;
    GLenum type;
    uint64_t srcHash;
    uint32_t srcLen;
};
constexpr size_t kMaxTrackedShaders = 8192;
static TrackedShaderEntry g_trackedShaders[kMaxTrackedShaders]{};
static size_t g_trackedShaderCount = 0;
static size_t g_trackedShaderEvictCursor = 0;

static void recordShaderCreated(GLuint shader, GLenum type) {
    if (shader == 0) return;
    mutexLock(&g_progCacheMutex);
    for (size_t i = 0; i < g_trackedShaderCount; ++i) {
        if (g_trackedShaders[i].shader == shader) {
            g_trackedShaders[i].program = 0;
            g_trackedShaders[i].type = type;
            g_trackedShaders[i].srcHash = 0;
            g_trackedShaders[i].srcLen = 0;
            mutexUnlock(&g_progCacheMutex);
            return;
        }
    }
    if (g_trackedShaderCount < kMaxTrackedShaders) {
        g_trackedShaders[g_trackedShaderCount++] = {shader, 0, type, 0, 0};
    } else {
        const size_t slot = g_trackedShaderEvictCursor++ % kMaxTrackedShaders;
        g_trackedShaders[slot] = {shader, 0, type, 0, 0};
    }
    mutexUnlock(&g_progCacheMutex);
}

static void recordShaderSourceHash(GLuint shader, GLsizei count,
                                   const GLchar* const* strings,
                                   const GLint* lengths) {
    if (shader == 0 || strings == nullptr || count <= 0) return;
    uint64_t h = 14695981039346656037ULL;
    uint32_t total = 0;
    for (GLsizei i = 0; i < count; ++i) {
        const GLchar* s = strings[i];
        if (s == nullptr) continue;
        size_t len = 0;
        if (lengths != nullptr && lengths[i] >= 0) {
            len = static_cast<size_t>(lengths[i]);
        } else {
            len = std::strlen(s);
        }
        for (size_t j = 0; j < len; ++j) {
            h ^= static_cast<uint8_t>(s[j]);
            h *= 1099511628211ULL;
        }
        h ^= 0xffULL;
        h *= 1099511628211ULL;
        total += static_cast<uint32_t>(len);
    }
    if (h == 0) h = 1;
    mutexLock(&g_progCacheMutex);
    for (size_t i = 0; i < g_trackedShaderCount; ++i) {
        if (g_trackedShaders[i].shader == shader) {
            g_trackedShaders[i].srcHash = h;
            g_trackedShaders[i].srcLen = total;
            mutexUnlock(&g_progCacheMutex);
            return;
        }
    }
    if (g_trackedShaderCount < kMaxTrackedShaders) {
        g_trackedShaders[g_trackedShaderCount++] = {shader, 0, 0, h, total};
    } else {
        const size_t slot = g_trackedShaderEvictCursor++ % kMaxTrackedShaders;
        g_trackedShaders[slot] = {shader, 0, 0, h, total};
    }
    mutexUnlock(&g_progCacheMutex);
}

// Caller must hold g_progCacheMutex.
static const TrackedShaderEntry* findTrackedShader(GLuint shader) {
    for (size_t i = 0; i < g_trackedShaderCount; ++i) {
        if (g_trackedShaders[i].shader == shader) {
            return &g_trackedShaders[i];
        }
    }
    return nullptr;
}

static void recordShaderAttachedLocked(GLuint program, GLuint shader) {
    if (shader == 0) return;
    for (size_t i = 0; i < g_trackedShaderCount; ++i) {
        if (g_trackedShaders[i].shader == shader) {
            g_trackedShaders[i].program = program;
            return;
        }
    }
    if (g_trackedShaderCount < kMaxTrackedShaders) {
        g_trackedShaders[g_trackedShaderCount++] = {shader, program, 0, 0, 0};
    } else {
        const size_t slot = g_trackedShaderEvictCursor++ % kMaxTrackedShaders;
        g_trackedShaders[slot] = {shader, program, 0, 0, 0};
    }
}

static void removeTrackedShaderLocked(GLuint shader) {
    if (shader == 0) return;
    for (size_t i = 0; i < g_trackedShaderCount; ++i) {
        if (g_trackedShaders[i].shader == shader) {
            g_trackedShaders[i] = g_trackedShaders[g_trackedShaderCount - 1];
            --g_trackedShaderCount;
            return;
        }
    }
}

static void clearProgramFromTrackedShadersLocked(GLuint program) {
    if (program == 0) return;
    for (size_t i = 0; i < g_trackedShaderCount; ++i) {
        if (g_trackedShaders[i].program == program) {
            g_trackedShaders[i].program = 0;
        }
    }
}

static GLuint findProgramForShader(GLuint shader) {
    mutexLock(&g_progCacheMutex);
    GLuint prog = 0;
    for (size_t i = 0; i < g_trackedShaderCount; ++i) {
        if (g_trackedShaders[i].shader == shader) {
            prog = g_trackedShaders[i].program;
            break;
        }
    }
    mutexUnlock(&g_progCacheMutex);
    return prog;
}

// ---------------------------------------------------------------------------
// GLES Program Binary Disk Cache (glGetProgramBinary / glProgramBinary)
//
// Real Racing 3 compiles and links ~565 GLSL programs across boot and race
// loading. When the GLES driver reports GL_NUM_PROGRAM_BINARY_FORMATS >= 1,
// caching linked program binaries on SD card avoids recompiling/re-linking on
// subsequent launches and races.
// ---------------------------------------------------------------------------
namespace {

constexpr GLenum kGlProgramBinaryLength = 0x8741;
constexpr GLenum kGlNumProgramBinaryFormats = 0x87FE;
constexpr GLenum kGlProgramBinaryRetrievableHint = 0x8257;
constexpr uint32_t kProgramCacheMagic = 0x31435047u;  // "GPC1"
constexpr uint32_t kProgramCacheVersion = 1u;
constexpr size_t kProgramCacheMaxEntries = 2048u;
constexpr size_t kProgramCacheMaxTotalBytes = 32u * 1024u * 1024u;
constexpr size_t kProgramCacheMaxSingleBytes = 2u * 1024u * 1024u;
constexpr const char* kProgramCacheDir = "sdmc:/switch/rr3-native-rehost/cache";
constexpr const char* kProgramCachePath =
    "sdmc:/switch/rr3-native-rehost/cache/gl_programs.bin";
constexpr const char* kProgramCacheTmpPath =
    "sdmc:/switch/rr3-native-rehost/cache/gl_programs.tmp";

using PfnGetProgramBinary = void (*)(GLuint, GLsizei, GLsizei*, GLenum*, void*);
using PfnProgramBinary = void (*)(GLuint, GLenum, const void*, GLsizei);
using PfnProgramParameteri = void (*)(GLuint, GLenum, GLint);

struct TrackedAttribBinding {
    GLuint index;
    char name[48];
};

struct TrackedProgramEntry {
    GLuint program{};
    GLuint shaders[8]{};
    uint8_t shaderCount{};
    TrackedAttribBinding attribs[16]{};
    uint8_t attribCount{};
    bool uncacheable{};
};

constexpr size_t kMaxTrackedPrograms = 4096;
TrackedProgramEntry g_trackedPrograms[kMaxTrackedPrograms]{};
size_t g_trackedProgramCount = 0;

struct ProgramBinaryCacheEntry {
    uint64_t key{};
    uint32_t format{};
    std::vector<uint8_t> bytes;
};

struct ProgramBinaryCacheState {
    bool initialized{false};
    bool supported{false};
    bool dirty{false};
    GLint numFormats{0};
    uint64_t driverHash{0};
    PfnGetProgramBinary pfnGetProgramBinary{nullptr};
    PfnProgramBinary pfnProgramBinary{nullptr};
    PfnProgramParameteri pfnProgramParameteri{nullptr};
    std::vector<ProgramBinaryCacheEntry> entries;
    size_t totalBytes{0};
    uint32_t loadedCount{0};
    uint32_t hitCount{0};
    uint32_t missCount{0};
    uint32_t loadFailCount{0};
    uint32_t capturedCount{0};
    uint32_t savedCount{0};
};

ProgramBinaryCacheState g_progCache{};
std::atomic<bool> g_progCacheUnsupported{false};

uint64_t fnv1aUpdate(uint64_t h, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t fnv1aUpdateStr(uint64_t h, const char* s) {
    if (s == nullptr) return fnv1aUpdate(h, "", 1);
    return fnv1aUpdate(h, s, std::strlen(s) + 1);
}

TrackedProgramEntry* findOrCreateTrackedProgram(GLuint program) {
    if (program == 0) return nullptr;
    for (size_t i = 0; i < g_trackedProgramCount; ++i) {
        if (g_trackedPrograms[i].program == program) {
            return &g_trackedPrograms[i];
        }
    }
    if (g_trackedProgramCount < kMaxTrackedPrograms) {
        TrackedProgramEntry& e = g_trackedPrograms[g_trackedProgramCount++];
        e = {};
        e.program = program;
        return &e;
    }
    return nullptr;
}

void resetTrackedProgram(GLuint program) {
    if (program == 0) return;
    for (size_t i = 0; i < g_trackedProgramCount; ++i) {
        if (g_trackedPrograms[i].program == program) {
            g_trackedPrograms[i] = {};
            g_trackedPrograms[i].program = program;
            return;
        }
    }
    if (g_trackedProgramCount < kMaxTrackedPrograms) {
        TrackedProgramEntry& e = g_trackedPrograms[g_trackedProgramCount++];
        e = {};
        e.program = program;
    }
}

void removeTrackedProgram(GLuint program) {
    if (program == 0) return;
    for (size_t i = 0; i < g_trackedProgramCount; ++i) {
        if (g_trackedPrograms[i].program == program) {
            g_trackedPrograms[i] = g_trackedPrograms[g_trackedProgramCount - 1];
            --g_trackedProgramCount;
            return;
        }
    }
}

void trackProgramAttach(GLuint program, GLuint shader) {
    TrackedProgramEntry* e = findOrCreateTrackedProgram(program);
    if (e == nullptr || shader == 0) return;
    for (uint8_t i = 0; i < e->shaderCount; ++i) {
        if (e->shaders[i] == shader) return;
    }
    if (e->shaderCount < 8) {
        e->shaders[e->shaderCount++] = shader;
    } else {
        e->uncacheable = true;
    }
}

void trackProgramDetach(GLuint program, GLuint shader) {
    if (program == 0 || shader == 0) return;
    for (size_t i = 0; i < g_trackedProgramCount; ++i) {
        if (g_trackedPrograms[i].program == program) {
            TrackedProgramEntry& e = g_trackedPrograms[i];
            for (uint8_t j = 0; j < e.shaderCount; ++j) {
                if (e.shaders[j] == shader) {
                    e.shaders[j] = e.shaders[e.shaderCount - 1];
                    --e.shaderCount;
                    return;
                }
            }
            return;
        }
    }
}

void trackProgramBindAttrib(GLuint program, GLuint index, const GLchar* name) {
    TrackedProgramEntry* e = findOrCreateTrackedProgram(program);
    if (e == nullptr || name == nullptr) return;
    const size_t len = std::strlen(name);
    if (len >= sizeof(TrackedAttribBinding::name)) {
        e->uncacheable = true;
        return;
    }
    for (uint8_t i = 0; i < e->attribCount; ++i) {
        if (std::strcmp(e->attribs[i].name, name) == 0) {
            e->attribs[i].index = index;
            return;
        }
    }
    if (e->attribCount < 16) {
        TrackedAttribBinding& b = e->attribs[e->attribCount++];
        b.index = index;
        std::memcpy(b.name, name, len + 1);
    } else {
        e->uncacheable = true;
    }
}

bool computeProgramCacheKey(GLuint program, uint64_t driverHash, uint64_t* outKey) {
    if (program == 0 || outKey == nullptr) return false;
    const TrackedProgramEntry* e = nullptr;
    for (size_t i = 0; i < g_trackedProgramCount; ++i) {
        if (g_trackedPrograms[i].program == program) {
            e = &g_trackedPrograms[i];
            break;
        }
    }
    if (e == nullptr || e->uncacheable || e->shaderCount == 0) {
        return false;
    }
    struct ShaderSig {
        uint32_t type;
        uint32_t len;
        uint64_t hash;
    };
    ShaderSig sigs[8]{};
    uint8_t sigCount = 0;
    bool hasVs = false;
    bool hasFs = false;
    for (uint8_t i = 0; i < e->shaderCount; ++i) {
        const TrackedShaderEntry* s = findTrackedShader(e->shaders[i]);
        if (s == nullptr || s->srcHash == 0) {
            return false;
        }
        if (s->type == GL_VERTEX_SHADER) hasVs = true;
        else if (s->type == GL_FRAGMENT_SHADER) hasFs = true;
        sigs[sigCount++] = {static_cast<uint32_t>(s->type), s->srcLen, s->srcHash};
    }
    if (!hasVs || !hasFs) {
        return false;
    }
    std::sort(sigs, sigs + sigCount, [](const ShaderSig& a, const ShaderSig& b) {
        if (a.type != b.type) return a.type < b.type;
        if (a.hash != b.hash) return a.hash < b.hash;
        return a.len < b.len;
    });

    TrackedAttribBinding sortedAttribs[16]{};
    for (uint8_t i = 0; i < e->attribCount; ++i) {
        sortedAttribs[i] = e->attribs[i];
    }
    std::sort(sortedAttribs, sortedAttribs + e->attribCount,
              [](const TrackedAttribBinding& a, const TrackedAttribBinding& b) {
                  if (a.index != b.index) return a.index < b.index;
                  return std::strcmp(a.name, b.name) < 0;
              });

    uint64_t h = 14695981039346656037ULL;
    h = fnv1aUpdate(h, &driverHash, sizeof(driverHash));
    h = fnv1aUpdate(h, &sigCount, sizeof(sigCount));
    for (uint8_t i = 0; i < sigCount; ++i) {
        h = fnv1aUpdate(h, &sigs[i], sizeof(sigs[i]));
    }
    h = fnv1aUpdate(h, &e->attribCount, sizeof(e->attribCount));
    for (uint8_t i = 0; i < e->attribCount; ++i) {
        h = fnv1aUpdate(h, &sortedAttribs[i].index, sizeof(sortedAttribs[i].index));
        h = fnv1aUpdateStr(h, sortedAttribs[i].name);
    }
    if (h == 0) h = 1;
    *outKey = h;
    return true;
}

void initProgramBinaryCacheLocked() {
    if (g_progCache.initialized) return;
    g_progCache.initialized = true;

    const char* vendor = reinterpret_cast<const char*>(::glGetString(GL_VENDOR));
    const char* renderer = reinterpret_cast<const char*>(::glGetString(GL_RENDERER));
    const char* version = reinterpret_cast<const char*>(::glGetString(GL_VERSION));
    uint64_t dh = 14695981039346656037ULL;
    dh = fnv1aUpdateStr(dh, vendor);
    dh = fnv1aUpdateStr(dh, renderer);
    dh = fnv1aUpdateStr(dh, version);
    g_progCache.driverHash = dh;

    GLint numFormats = 0;
    while (::glGetError() != GL_NO_ERROR) {}
    ::glGetIntegerv(kGlNumProgramBinaryFormats, &numFormats);
    if (::glGetError() != GL_NO_ERROR) {
        numFormats = 0;
    }
    g_progCache.numFormats = numFormats;

    g_progCache.pfnGetProgramBinary = reinterpret_cast<PfnGetProgramBinary>(
        ::eglGetProcAddress("glGetProgramBinary"));
    if (g_progCache.pfnGetProgramBinary == nullptr) {
        g_progCache.pfnGetProgramBinary = reinterpret_cast<PfnGetProgramBinary>(
            ::eglGetProcAddress("glGetProgramBinaryOES"));
    }
    g_progCache.pfnProgramBinary = reinterpret_cast<PfnProgramBinary>(
        ::eglGetProcAddress("glProgramBinary"));
    if (g_progCache.pfnProgramBinary == nullptr) {
        g_progCache.pfnProgramBinary = reinterpret_cast<PfnProgramBinary>(
            ::eglGetProcAddress("glProgramBinaryOES"));
    }
    g_progCache.pfnProgramParameteri = reinterpret_cast<PfnProgramParameteri>(
        ::eglGetProcAddress("glProgramParameteri"));

    g_progCache.supported =
        numFormats > 0 &&
        g_progCache.pfnGetProgramBinary != nullptr &&
        g_progCache.pfnProgramBinary != nullptr;
    if (!g_progCache.supported) {
        g_progCacheUnsupported.store(true, std::memory_order_relaxed);
    }

    if (g_progCache.supported) {
        std::FILE* f = std::fopen(kProgramCachePath, "rb");
        if (f != nullptr) {
            struct FileHeader {
                uint32_t magic;
                uint32_t version;
                uint64_t driverHash;
                uint32_t entryCount;
                uint32_t reserved;
            } hdr{};
            if (std::fread(&hdr, sizeof(hdr), 1, f) == 1 &&
                hdr.magic == kProgramCacheMagic &&
                hdr.version == kProgramCacheVersion &&
                hdr.driverHash == g_progCache.driverHash &&
                hdr.entryCount <= kProgramCacheMaxEntries) {
                g_progCache.entries.reserve(hdr.entryCount);
                for (uint32_t i = 0; i < hdr.entryCount; ++i) {
                    struct EntryHeader {
                        uint64_t key;
                        uint32_t format;
                        uint32_t size;
                    } eh{};
                    if (std::fread(&eh, sizeof(eh), 1, f) != 1) break;
                    if (eh.size == 0 || eh.size > kProgramCacheMaxSingleBytes ||
                        g_progCache.totalBytes + eh.size > kProgramCacheMaxTotalBytes) {
                        break;
                    }
                    ProgramBinaryCacheEntry entry{};
                    entry.key = eh.key;
                    entry.format = eh.format;
                    entry.bytes.resize(eh.size);
                    if (std::fread(entry.bytes.data(), 1, eh.size, f) != eh.size) {
                        break;
                    }
                    g_progCache.totalBytes += eh.size;
                    g_progCache.entries.push_back(std::move(entry));
                }
                g_progCache.loadedCount =
                    static_cast<uint32_t>(g_progCache.entries.size());
            }
            std::fclose(f);
        }
    }

    char detail[256];
    std::snprintf(detail, sizeof(detail),
                  "formats=%d supported=%d loaded=%u bytes=%zu driver=0x%016llx renderer=\"%.80s\"",
                  static_cast<int>(g_progCache.numFormats),
                  g_progCache.supported ? 1 : 0,
                  g_progCache.loadedCount,
                  g_progCache.totalBytes,
                  static_cast<unsigned long long>(g_progCache.driverHash),
                  renderer != nullptr ? renderer : "-");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "gl-prog-cache-init", g_progCache.loadedCount,
                        static_cast<unsigned long long>(g_progCache.numFormats),
                        detail);
}

ProgramBinaryCacheEntry* findProgramCacheEntryLocked(uint64_t key) {
    for (auto& e : g_progCache.entries) {
        if (e.key == key) return &e;
    }
    return nullptr;
}

void storeProgramCacheEntryLocked(uint64_t key, uint32_t format,
                                  const uint8_t* data, size_t size) {
    if (size == 0 || size > kProgramCacheMaxSingleBytes || data == nullptr) return;
    if (ProgramBinaryCacheEntry* existing = findProgramCacheEntryLocked(key)) {
        g_progCache.totalBytes -= existing->bytes.size();
        existing->format = format;
        existing->bytes.assign(data, data + size);
        g_progCache.totalBytes += size;
        g_progCache.dirty = true;
        return;
    }
    if (g_progCache.entries.size() >= kProgramCacheMaxEntries ||
        g_progCache.totalBytes + size > kProgramCacheMaxTotalBytes) {
        return;
    }
    ProgramBinaryCacheEntry entry{};
    entry.key = key;
    entry.format = format;
    entry.bytes.assign(data, data + size);
    g_progCache.totalBytes += size;
    g_progCache.entries.push_back(std::move(entry));
    g_progCache.dirty = true;
    ++g_progCache.capturedCount;
}

} // namespace

// THE PORT'S OWN BINDS.  Set while the port binds a framebuffer for its own
// reasons (the blit into the window), so the tracer does not redirect them.
static bool g_hostBinding = false;

void guestViewSetHostBinding(bool hostBinding) {
    g_hostBinding = hostBinding;
}

bool guestViewHostBinding() {
    return g_hostBinding;
}

// THE SIZE OF THE GUEST'S RENDER TARGETS, FROM THE GUEST'S OWN CALLS.
//
// Two small tables: the size of every texture the guest creates, and the
// texture every framebuffer has attached to it.  Together they give the size
// of the guest's scene framebuffer -- which is the number the present path
// has to scale, and the number that says whether the view is bigger than the
// screen.
//
// No GL query is involved on purpose.  The devkitPro GLES2 header has no
// glGetTexLevelParameteriv, and the alternative (binding the texture to a
// texture unit to ask it) would change state in the middle of the guest's
// frame.  The guest already told us everything, in calls we are wrapping
// anyway.
namespace {
struct GuestTextureSize {
    uint32_t id;
    uint32_t width;
    uint32_t height;
};
constexpr size_t kMaxGuestTextures = 64;
GuestTextureSize g_guestTextures[kMaxGuestTextures];
size_t g_guestTextureCount = 0;
size_t g_guestTextureEvict = 0;

struct GuestFramebufferAttachment {
    uint32_t fbo;
    uint32_t texture;
};
constexpr size_t kMaxGuestAttachments = 32;
GuestFramebufferAttachment g_guestAttachments[kMaxGuestAttachments];
size_t g_guestAttachmentCount = 0;
size_t g_guestAttachmentEvict = 0;

void guestRememberTextureSize(uint32_t id, uint32_t width, uint32_t height) {
    if (id == 0) return;
    for (size_t i = 0; i < g_guestTextureCount; ++i) {
        if (g_guestTextures[i].id == id) {
            g_guestTextures[i].width = width;
            g_guestTextures[i].height = height;
            return;
        }
    }
    if (g_guestTextureCount < kMaxGuestTextures) {
        g_guestTextures[g_guestTextureCount].id = id;
        g_guestTextures[g_guestTextureCount].width = width;
        g_guestTextures[g_guestTextureCount].height = height;
        g_guestTextureCount += 1;
    } else {
        const size_t slot = g_guestTextureEvict++ % kMaxGuestTextures;
        g_guestTextures[slot] = {id, width, height};
    }
}

void guestForgetTextureSize(uint32_t id) {
    if (id == 0) return;
    for (size_t i = 0; i < g_guestTextureCount; ++i) {
        if (g_guestTextures[i].id == id) {
            g_guestTextures[i] = g_guestTextures[g_guestTextureCount - 1];
            --g_guestTextureCount;
            return;
        }
    }
}

void guestRememberAttachment(uint32_t fbo, uint32_t texture) {
    if (fbo == 0) return;
    for (size_t i = 0; i < g_guestAttachmentCount; ++i) {
        if (g_guestAttachments[i].fbo == fbo) {
            g_guestAttachments[i].texture = texture;
            return;
        }
    }
    if (g_guestAttachmentCount < kMaxGuestAttachments) {
        g_guestAttachments[g_guestAttachmentCount].fbo = fbo;
        g_guestAttachments[g_guestAttachmentCount].texture = texture;
        g_guestAttachmentCount += 1;
    } else {
        const size_t slot = g_guestAttachmentEvict++ % kMaxGuestAttachments;
        g_guestAttachments[slot] = {fbo, texture};
    }
}

void guestForgetAttachment(uint32_t fbo) {
    if (fbo == 0) return;
    for (size_t i = 0; i < g_guestAttachmentCount; ++i) {
        if (g_guestAttachments[i].fbo == fbo) {
            g_guestAttachments[i] = g_guestAttachments[g_guestAttachmentCount - 1];
            --g_guestAttachmentCount;
            return;
        }
    }
}

uint32_t guestTextureWidth(uint32_t texture) {
    for (size_t i = 0; i < g_guestTextureCount; ++i) {
        if (g_guestTextures[i].id == texture) {
            return g_guestTextures[i].width;
        }
    }
    return 0;
}

uint32_t guestTextureHeight(uint32_t texture) {
    for (size_t i = 0; i < g_guestTextureCount; ++i) {
        if (g_guestTextures[i].id == texture) {
            return g_guestTextures[i].height;
        }
    }
    return 0;
}
} // namespace

uint32_t guestFramebufferTextureWidth(uint32_t fbo) {
    for (size_t i = 0; i < g_guestAttachmentCount; ++i) {
        if (g_guestAttachments[i].fbo == fbo) {
            return guestTextureWidth(g_guestAttachments[i].texture);
        }
    }
    return 0;
}

uint32_t guestFramebufferTextureHeight(uint32_t fbo) {
    for (size_t i = 0; i < g_guestAttachmentCount; ++i) {
        if (g_guestAttachments[i].fbo == fbo) {
            return guestTextureHeight(g_guestAttachments[i].texture);
        }
    }
    return 0;
}

void enableGuestViewGlTrace(const char* progressPath) {
    g_progressPath = progressPath;
    g_lastStage = 0;
    g_seenStages = 0;
    // THE THREAD THAT OWNS THE EGL CONTEXT.  The port makes the context
    // current on this thread only, so a GL call from any other thread has no
    // context -- and that is the fact the no-context observer reports.
    g_glContextOwnerHandle.store(threadGetCurHandle(), std::memory_order_relaxed);
    g_traceTpidrEl0 = readTpidrEl0();
    g_traceCanary = readGuestCanary(g_traceTpidrEl0);
    g_traceCanaryReadable = g_traceTpidrEl0 != 0;
    g_vectorGrowth240Calls = 0;
    g_vectorStorage40Calls = 0;
    g_postStage30MemcpyReturned = false;
    g_postStage30FreeTraced = false;
    g_second40Caller = 0;
    g_copyCaller = 0;
    g_copyDestination = 0;
    g_copySource = 0;
    g_copyLength = 0;
    g_freeCaller = 0;
    g_freeAddress = 0;
    g_glCaller = 0;
    g_glObject = 0;
    g_glStats = {};
    // Draw counters stay armed after disableGuestViewGlTrace so the frame
    // loop still attributes guest GL traffic.
    g_glStatsEnabled = true;
    g_enabled = true;
}

void disableGuestViewGlTrace() {
    g_enabled = false;
    g_progressPath = nullptr;
    g_traceTpidrEl0 = 0;
    g_traceCanary = 0;
    g_traceCanaryReadable = false;
    g_vectorGrowth240Calls = 0;
    g_vectorStorage40Calls = 0;
    g_postStage30MemcpyReturned = false;
    g_postStage30FreeTraced = false;
    g_second40Caller = 0;
    g_copyCaller = 0;
    g_copyDestination = 0;
    g_copySource = 0;
    g_copyLength = 0;
    g_freeCaller = 0;
    g_freeAddress = 0;
    g_glCaller = 0;
    g_glObject = 0;
}

const GLubyte* guestViewTracedGlGetString(GLenum name) {
    noteGlCallWithoutContext("glGetString",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (!g_enabled || glStringName(name) == nullptr) {
        return ::glGetString(name);
    }
    checkpoint(name, false);
    const GLubyte* result = ::glGetString(name);
    checkpoint(name, true);
    return result;
}

void* guestViewTracedMalloc(size_t size) {
    if (!g_enabled || g_checkpointInProgress) {
        return std::malloc(size);
    }

    unsigned int vectorCall = 0;
    if (size == 0x240) {
        vectorCall = ++g_vectorGrowth240Calls;
        if (vectorCall > 1) {
            return std::malloc(size);
        }
    }
    else if (size == 0x40) {
        if (!guestViewTraceReached(26)) {
            return std::malloc(size);
        }
        vectorCall = ++g_vectorStorage40Calls;
        if (vectorCall > 2) {
            return std::malloc(size);
        }
    }
    const char* kind = allocationKind(size, vectorCall);
    if (kind == nullptr) {
        return std::malloc(size);
    }

    const uintptr_t caller = reinterpret_cast<uintptr_t>(
        __builtin_return_address(0));
    if (size == 0x40 && vectorCall == 2) {
        g_second40Caller = caller;
    }
    char enterPhase[64]{};
    const int enterWritten = __builtin_snprintf(
        enterPhase, sizeof(enterPhase), "view-post-gl-malloc-%s-enter", kind);
    if (enterWritten > 0 &&
        static_cast<unsigned int>(enterWritten) < sizeof(enterPhase)) {
        checkpointPhase(enterPhase, allocationStage(size, vectorCall, false),
                        static_cast<unsigned long long>(caller));
    }

    void* result = std::malloc(size);

    char returnPhase[64]{};
    const int returnWritten = __builtin_snprintf(
        returnPhase, sizeof(returnPhase), "view-post-gl-malloc-%s-return", kind);
    if (returnWritten > 0 &&
        static_cast<unsigned int>(returnWritten) < sizeof(returnPhase)) {
        checkpointPhase(returnPhase, allocationStage(size, vectorCall, true),
                        static_cast<unsigned long long>(
                            reinterpret_cast<uintptr_t>(result)));
    }
    return result;
}

extern "C" void* guestViewTracedMemcpyBody(void* destination, const void* source,
                                            size_t length, uintptr_t guestFp,
                                            uintptr_t guestLr) {
    // The caller's frame pointer and return address, captured by the assembly
    // stub in source/guest_frame_probe.s BEFORE it established a frame of its
    // own. For a guest call through the PLT these are the guest's own values,
    // which is the whole point: guestLr lets the frame probe ask "is the caller
    // inside the container-teardown function?" and guestFp is that function's
    // live frame pointer. Costs two relaxed atomic increments and a range
    // compare on the guest's hot path, and nothing else.
    guestFrameObserve(guestFp, guestLr, reinterpret_cast<uintptr_t>(destination),
                      "memcpy");

    if (!g_enabled || g_checkpointInProgress || !guestViewTraceReached(30) ||
        g_postStage30MemcpyReturned) {
        return std::memcpy(destination, source, length);
    }

    const uintptr_t caller = guestLr;
    g_copyCaller = caller;
    g_copyDestination = reinterpret_cast<uintptr_t>(destination);
    g_copySource = reinterpret_cast<uintptr_t>(source);
    g_copyLength = length;
    checkpointPhase("view-post-gl-memcpy-enter", 31,
                    static_cast<unsigned long long>(caller));
    void* result = std::memcpy(destination, source, length);
    g_postStage30MemcpyReturned = true;
    checkpointPhase("view-post-gl-memcpy-return", 32,
                    static_cast<unsigned long long>(
                        reinterpret_cast<uintptr_t>(result)));
    return result;
}

void guestViewTracedFree(void* allocation) {
    // Fast path during normal gameplay: skip global atomic RMW sequence
    // tracking on every free() unless diagnostics are explicitly active.
    if (g_enabled || rr3::gfxPerCallLog()) {
        const uintptr_t p = reinterpret_cast<uintptr_t>(allocation);
        const uintptr_t total =
            g_freeSeqTotal.fetch_add(1, std::memory_order_relaxed) + 1;
        const uintptr_t last =
            g_freeSeqLast.load(std::memory_order_relaxed);
        uintptr_t run = 1;
        if (last != 0 && p != 0) {
            const uintptr_t delta = last - p;
            if (delta == g_freeSeqStride.load(std::memory_order_relaxed)) {
                run = g_freeSeqRun.fetch_add(1, std::memory_order_relaxed) + 1;
            } else {
                g_freeSeqStride.store(delta, std::memory_order_relaxed);
                g_freeSeqRun.store(1, std::memory_order_relaxed);
            }
        }
        g_freeSeqLast.store(p, std::memory_order_relaxed);
        uintptr_t best = g_freeSeqLongestRun.load(std::memory_order_relaxed);
        if (run > best) {
            g_freeSeqLongestRun.store(run, std::memory_order_relaxed);
            g_freeSeqLongestStride.store(
                g_freeSeqStride.load(std::memory_order_relaxed),
                std::memory_order_relaxed);
        }
        const bool firstFew = total <= 8;
        const bool milestone = run == 64 || run == 1024 || run == 16384 ||
                               run == 131072 || run == 1048576;
        if (rr3::gfxPerCallLog() && (firstFew || milestone)) {
            char line[256];
            __builtin_snprintf(line, sizeof(line),
                "total=%llu ptr=0x%llx prev=0x%llx stride=0x%llx run=%llu "
                "longest_run=%llu longest_stride=0x%llx caller=0x%llx "
                "note=constant_stride_run_means_a_reverse_teardown_walking_down",
                (unsigned long long)total, (unsigned long long)p,
                (unsigned long long)last,
                (unsigned long long)g_freeSeqStride.load(std::memory_order_relaxed),
                (unsigned long long)run,
                (unsigned long long)g_freeSeqLongestRun.load(std::memory_order_relaxed),
                (unsigned long long)g_freeSeqLongestStride.load(std::memory_order_relaxed),
                (unsigned long long)reinterpret_cast<uintptr_t>(
                    __builtin_return_address(0)));
            (void)appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "guest-free-seq", 0, 0, line);
        }
    }

    if (!g_enabled || g_checkpointInProgress ||
        !g_postStage30MemcpyReturned || g_postStage30FreeTraced) {
        std::free(allocation);
        return;
    }

    g_postStage30FreeTraced = true;
    const uintptr_t caller = reinterpret_cast<uintptr_t>(
        __builtin_return_address(0));
    g_freeCaller = caller;
    g_freeAddress = reinterpret_cast<uintptr_t>(allocation);
    checkpointPhase("view-post-gl-free-enter", 33,
                    static_cast<unsigned long long>(caller));
    std::free(allocation);
    checkpointPhase("view-post-gl-free-return", 34,
                    static_cast<unsigned long long>(g_freeAddress));
}

void* guestViewTracedMemset(void* destination, int value, size_t length) {
    if (!g_enabled) {
        return std::memset(destination, value, length);
    }
    const char* kind = memsetKind(length);
    if (kind == nullptr) {
        return std::memset(destination, value, length);
    }

    const uintptr_t caller = reinterpret_cast<uintptr_t>(
        __builtin_return_address(0));
    char enterPhase[64]{};
    const int enterWritten = __builtin_snprintf(
        enterPhase, sizeof(enterPhase), "view-post-gl-memset-%s-enter", kind);
    if (enterWritten > 0 &&
        static_cast<unsigned int>(enterWritten) < sizeof(enterPhase)) {
        checkpointPhase(enterPhase, memsetStage(length, false),
                        static_cast<unsigned long long>(caller));
    }

    void* result = std::memset(destination, value, length);

    char returnPhase[64]{};
    const int returnWritten = __builtin_snprintf(
        returnPhase, sizeof(returnPhase), "view-post-gl-memset-%s-return", kind);
    if (returnWritten > 0 &&
        static_cast<unsigned int>(returnWritten) < sizeof(returnPhase)) {
        checkpointPhase(returnPhase, memsetStage(length, true),
                        static_cast<unsigned long long>(
                            reinterpret_cast<uintptr_t>(result)));
    }
    return result;
}

GLuint guestViewTracedGlCreateShader(GLenum type) {
    // BEFORE the early-out: a worker thread takes exactly this path, and a
    // worker thread is the one with no EGL context.  See the observer's
    // comment above.
    noteGlCallWithoutContext("glCreateShader",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (!g_enabled || g_checkpointInProgress) {
        const GLuint shader = ::glCreateShader(type);
        recordShaderCreated(shader, type);
        return shader;
    }
    g_glCaller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    g_glObject = 0;
    checkpointPhase("view-gl-create-shader-enter", 38, type);
    const GLuint shader = ::glCreateShader(type);
    recordShaderCreated(shader, type);
    g_glObject = shader;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "glCreateShader",
                        static_cast<unsigned long long>(shader),
                        static_cast<unsigned long long>(type));
    checkpointPhase("view-gl-create-shader-return", 39, shader);
    return shader;
}

void guestViewTracedGlShaderSource(GLuint shader, GLsizei count,
                                   const GLchar* const* strings, const GLint* lengths) {
    noteGlCallWithoutContext("glShaderSource",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    recordShaderSourceHash(shader, count, strings, lengths);
    if (!g_enabled || g_checkpointInProgress) {
        ::glShaderSource(shader, count, strings, lengths);
        return;
    }
    g_glCaller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    g_glObject = shader;
    uint32_t total = 0;
    for (GLsizei i = 0; i < count && strings != nullptr; ++i) {
        if (strings[i] == nullptr) continue;
        if (lengths != nullptr && lengths[i] > 0) {
            total += static_cast<uint32_t>(lengths[i]);
        } else {
            const GLchar* s = strings[i];
            while (*s++) ++total;
        }
    }
    char preview[48]{};
    if (count > 0 && strings != nullptr && strings[0] != nullptr) {
        const GLchar* s = strings[0];
        for (int i = 0; i < 40 && s[i] != '\0'; ++i) {
            const char c = s[i];
            preview[i] = (c >= 32 && c < 127) ? c : '.';
        }
    }
    guestViewWideLog("glShaderSource",
                     static_cast<unsigned long long>(shader),
                     static_cast<unsigned long long>(total), preview);
    checkpointPhase("view-gl-shader-source-enter", 40, static_cast<uint64_t>(count));
    ::glShaderSource(shader, count, strings, lengths);
    checkpointPhase("view-gl-shader-source-return", 41, shader);
}

GLuint guestViewTracedGlCreateProgram() {
    noteGlCallWithoutContext("glCreateProgram",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    const GLuint program = ::glCreateProgram();
    if (program != 0 && !g_progCacheUnsupported.load(std::memory_order_relaxed)) {
        mutexLock(&g_progCacheMutex);
        resetTrackedProgram(program);
        mutexUnlock(&g_progCacheMutex);
    }
    return program;
}

void guestViewTracedGlDeleteProgram(GLuint program) {
    noteGlCallWithoutContext("glDeleteProgram",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (program != 0) {
        mutexLock(&g_progCacheMutex);
        clearProgramFromTrackedShadersLocked(program);
        if (!g_progCacheUnsupported.load(std::memory_order_relaxed)) {
            removeTrackedProgram(program);
        }
        mutexUnlock(&g_progCacheMutex);
    }
    ::glDeleteProgram(program);
}

void guestViewTracedGlDeleteShader(GLuint shader) {
    noteGlCallWithoutContext("glDeleteShader",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (shader != 0) {
        mutexLock(&g_progCacheMutex);
        removeTrackedShaderLocked(shader);
        mutexUnlock(&g_progCacheMutex);
    }
    ::glDeleteShader(shader);
}

void guestViewTracedGlAttachShader(GLuint program, GLuint shader) {
    noteGlCallWithoutContext("glAttachShader",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    mutexLock(&g_progCacheMutex);
    recordShaderAttachedLocked(program, shader);
    if (!g_progCacheUnsupported.load(std::memory_order_relaxed)) {
        trackProgramAttach(program, shader);
    }
    mutexUnlock(&g_progCacheMutex);
    ::glAttachShader(program, shader);
}

void guestViewTracedGlDetachShader(GLuint program, GLuint shader) {
    noteGlCallWithoutContext("glDetachShader",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (!g_progCacheUnsupported.load(std::memory_order_relaxed)) {
        mutexLock(&g_progCacheMutex);
        trackProgramDetach(program, shader);
        mutexUnlock(&g_progCacheMutex);
    }
    ::glDetachShader(program, shader);
}

void guestViewTracedGlBindAttribLocation(GLuint program, GLuint index,
                                         const GLchar* name) {
    noteGlCallWithoutContext("glBindAttribLocation",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (!g_progCacheUnsupported.load(std::memory_order_relaxed)) {
        mutexLock(&g_progCacheMutex);
        trackProgramBindAttrib(program, index, name);
        mutexUnlock(&g_progCacheMutex);
    }
    ::glBindAttribLocation(program, index, name);
}

void guestViewTracedGlCompileShader(GLuint shader) {
    // BEFORE the early-out: see the observer's comment.  A shader compiled on
    // a thread with no context is the single most suspicious thing a guest
    // can do to an NVN driver.
    noteGlCallWithoutContext("glCompileShader",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    const bool probeTrace = g_enabled && !g_checkpointInProgress;
    if (probeTrace) {
        g_glCaller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        g_glObject = shader;
        checkpointPhase("view-gl-compile-shader-enter", 42, shader);
    }
    ::glCompileShader(shader);
    {
        GLint compiled = 0;
        ::glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        if (compiled == 0) {
            ++g_glStats.shaderCompileFails;
            g_glStats.lastFailedShader = shader;

            GLint logLen = 0;
            ::glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLen);
            char infoLog[512] = {0};
            if (logLen > 0) {
                GLsizei actual = 0;
                ::glGetShaderInfoLog(shader, sizeof(infoLog) - 1, &actual, infoLog);
                for (GLsizei i = 0; i < actual; ++i) {
                    if (infoLog[i] == '\r' || infoLog[i] == '\n') {
                        infoLog[i] = ' ';
                    }
                }
            }

            const GLuint prog = findProgramForShader(shader);
            char details[640];
            std::snprintf(details, sizeof(details),
                          "shader=%u program=%u status=%d log=\"%s\"",
                          static_cast<unsigned>(shader), static_cast<unsigned>(prog),
                          static_cast<int>(compiled), infoLog[0] ? infoLog : "none");
            reportGlFailure("shader-compile-fail", shader, prog, details);
        }
    }
    if (probeTrace) {
        checkpointPhase("view-gl-compile-shader-return", 43, shader);
    }
}

void guestViewTracedGlLinkProgram(GLuint program) {
    // BEFORE the early-out: see the observer's comment.
    noteGlCallWithoutContext("glLinkProgram",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    const bool probeTrace = g_enabled && !g_checkpointInProgress;
    if (probeTrace) {
        g_glCaller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        g_glObject = program;
        checkpointPhase("view-gl-link-program-enter", 44, program);
    }

    uint64_t cacheKey = 0;
    bool cacheSupported = false;
    bool hasKey = false;
    bool loadedFromCache = false;
    PfnProgramBinary pfnProgramBinary = nullptr;
    PfnGetProgramBinary pfnGetProgramBinary = nullptr;
    PfnProgramParameteri pfnProgramParameteri = nullptr;

    if (!g_progCacheUnsupported.load(std::memory_order_relaxed)) {
        mutexLock(&g_progCacheMutex);
        initProgramBinaryCacheLocked();
        cacheSupported = g_progCache.supported;
        pfnProgramBinary = g_progCache.pfnProgramBinary;
        pfnGetProgramBinary = g_progCache.pfnGetProgramBinary;
        pfnProgramParameteri = g_progCache.pfnProgramParameteri;
        if (cacheSupported) {
            hasKey = computeProgramCacheKey(program, g_progCache.driverHash, &cacheKey);
            if (hasKey) {
                ProgramBinaryCacheEntry* hit = findProgramCacheEntryLocked(cacheKey);
                if (hit != nullptr && !hit->bytes.empty()) {
                    const GLenum fmt = static_cast<GLenum>(hit->format);
                    const GLsizei sz = static_cast<GLsizei>(hit->bytes.size());
                    const void* ptr = hit->bytes.data();
                    while (::glGetError() != GL_NO_ERROR) {}
                    pfnProgramBinary(program, fmt, ptr, sz);
                    GLint linked = 0;
                    ::glGetProgramiv(program, GL_LINK_STATUS, &linked);
                    if (::glGetError() == GL_NO_ERROR && linked == GL_TRUE) {
                        ++g_progCache.hitCount;
                        loadedFromCache = true;
                    } else {
                        ++g_progCache.loadFailCount;
                        while (::glGetError() != GL_NO_ERROR) {}
                    }
                }
            }
        }
        mutexUnlock(&g_progCacheMutex);
    }

    if (!loadedFromCache) {
        if (cacheSupported && hasKey && pfnProgramParameteri != nullptr) {
            pfnProgramParameteri(program, kGlProgramBinaryRetrievableHint, GL_TRUE);
        }
        ::glLinkProgram(program);
    }

    GLint linked = 0;
    ::glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked == 0) {
        ++g_glStats.programLinkFails;
        g_glStats.lastFailedProgram = program;

        GLint logLen = 0;
        ::glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLen);
        char infoLog[512] = {0};
        if (logLen > 0) {
            GLsizei actual = 0;
            ::glGetProgramInfoLog(program, sizeof(infoLog) - 1, &actual, infoLog);
            for (GLsizei i = 0; i < actual; ++i) {
                if (infoLog[i] == '\r' || infoLog[i] == '\n') {
                    infoLog[i] = ' ';
                }
            }
        }

        GLint attachedCount = 0;
        GLuint attached[8] = {0};
        ::glGetAttachedShaders(program, 8, &attachedCount, attached);
        char attachedStr[64] = {0};
        if (attachedCount > 0) {
            int off = 0;
            for (GLint i = 0; i < attachedCount && off < static_cast<int>(sizeof(attachedStr)) - 12; ++i) {
                off += std::snprintf(attachedStr + off, sizeof(attachedStr) - off, "%s%u", i > 0 ? "," : "", attached[i]);
            }
        } else {
            std::snprintf(attachedStr, sizeof(attachedStr), "none");
        }

        char details[640];
        std::snprintf(details, sizeof(details),
                      "program=%u shaders=[%s] status=%d log=\"%s\"",
                      static_cast<unsigned>(program), attachedStr,
                      static_cast<int>(linked), infoLog[0] ? infoLog : "none");
        reportGlFailure("gl-link-fail", program, 0, details);
    } else if (!loadedFromCache && cacheSupported && hasKey &&
               pfnGetProgramBinary != nullptr) {
        GLint binLen = 0;
        while (::glGetError() != GL_NO_ERROR) {}
        ::glGetProgramiv(program, kGlProgramBinaryLength, &binLen);
        if (::glGetError() == GL_NO_ERROR && binLen > 0 &&
            static_cast<size_t>(binLen) <= kProgramCacheMaxSingleBytes) {
            std::vector<uint8_t> buf(static_cast<size_t>(binLen));
            GLsizei actualLen = 0;
            GLenum binFormat = 0;
            pfnGetProgramBinary(program, binLen, &actualLen, &binFormat, buf.data());
            if (::glGetError() == GL_NO_ERROR && actualLen > 0 &&
                actualLen <= binLen) {
                mutexLock(&g_progCacheMutex);
                ++g_progCache.missCount;
                storeProgramCacheEntryLocked(cacheKey,
                                             static_cast<uint32_t>(binFormat),
                                             buf.data(),
                                             static_cast<size_t>(actualLen));
                mutexUnlock(&g_progCacheMutex);
            } else {
                while (::glGetError() != GL_NO_ERROR) {}
            }
        } else {
            mutexLock(&g_progCacheMutex);
            ++g_progCache.missCount;
            mutexUnlock(&g_progCacheMutex);
            while (::glGetError() != GL_NO_ERROR) {}
        }
    }
    if (probeTrace) {
        checkpointPhase("view-gl-link-program-return", 45, program);
    }
}

void flushGuestProgramBinaryCache() {
    mutexLock(&g_progCacheMutex);
    if (!g_progCache.initialized) {
        mutexUnlock(&g_progCacheMutex);
        return;
    }
    bool savedNow = false;
    if (g_progCache.supported && g_progCache.dirty && !g_progCache.entries.empty()) {
        ::mkdir(kProgramCacheDir, 0777);
        std::FILE* f = std::fopen(kProgramCacheTmpPath, "wb");
        if (f != nullptr) {
            std::setvbuf(f, nullptr, _IOFBF, 65536);
            struct FileHeader {
                uint32_t magic;
                uint32_t version;
                uint64_t driverHash;
                uint32_t entryCount;
                uint32_t reserved;
            } hdr{kProgramCacheMagic, kProgramCacheVersion, g_progCache.driverHash,
                  static_cast<uint32_t>(g_progCache.entries.size()), 0u};
            bool ok = std::fwrite(&hdr, sizeof(hdr), 1, f) == 1;
            for (const auto& e : g_progCache.entries) {
                if (!ok) break;
                struct EntryHeader {
                    uint64_t key;
                    uint32_t format;
                    uint32_t size;
                } eh{e.key, e.format, static_cast<uint32_t>(e.bytes.size())};
                ok = std::fwrite(&eh, sizeof(eh), 1, f) == 1 &&
                     std::fwrite(e.bytes.data(), 1, e.bytes.size(), f) == e.bytes.size();
            }
            const int closeRc = std::fclose(f);
            if (ok && closeRc == 0) {
                std::remove(kProgramCachePath);
                if (std::rename(kProgramCacheTmpPath, kProgramCachePath) == 0) {
                    g_progCache.dirty = false;
                    ++g_progCache.savedCount;
                    savedNow = true;
                } else {
                    std::remove(kProgramCacheTmpPath);
                }
            } else {
                std::remove(kProgramCacheTmpPath);
            }
        }
    }
    char detail[256];
    std::snprintf(detail, sizeof(detail),
                  "supported=%d formats=%d hits=%u misses=%u load_fail=%u loaded=%u "
                  "captured=%u entries=%zu bytes=%zu saved=%u flushed=%d",
                  g_progCache.supported ? 1 : 0,
                  static_cast<int>(g_progCache.numFormats),
                  g_progCache.hitCount,
                  g_progCache.missCount,
                  g_progCache.loadFailCount,
                  g_progCache.loadedCount,
                  g_progCache.capturedCount,
                  g_progCache.entries.size(),
                  g_progCache.totalBytes,
                  g_progCache.savedCount,
                  savedNow ? 1 : 0);
    const uint32_t hits = g_progCache.hitCount;
    const uint32_t misses = g_progCache.missCount;
    mutexUnlock(&g_progCacheMutex);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "gl-prog-cache-stats", hits, misses, detail);
}

void guestViewTracedGlShaderBinary(GLsizei count, const GLuint* shaders,
                                   GLenum binaryformat, const void* binary,
                                   GLsizei length) {
    noteGlCallWithoutContext("glShaderBinary",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "glShaderBinary",
                        static_cast<unsigned long long>(count),
                        static_cast<unsigned long long>(length),
                        binary != nullptr ? "bin" : "null");
    ::glShaderBinary(count, shaders, binaryformat, binary, length);
}

bool guestViewTraceReached(unsigned int stage) {
    return stage < 64 && (g_seenStages & (1ULL << stage)) != 0;
}


void guestViewTraceSyncBlocked(const char* primitive, unsigned int stage) {
    if (g_progressPath == nullptr || primitive == nullptr || g_checkpointInProgress) {
        return;
    }
    char phase[96]{};
    const int written = __builtin_snprintf(phase, sizeof(phase),
        "view-sync-blocked-%s", primitive);
    if (written <= 0 || static_cast<unsigned int>(written) >= sizeof(phase)) {
        return;
    }
    // durable=false: see checkpointPhase. This is the only caller that can fire
    // twice a second per blocked guest thread, and it is the caller that turned
    // a diagnostic breadcrumb into a whole-card fsync on the emulated SDMC.
    checkpointPhase(phase, stage, 0, false);
}

unsigned int guestViewTraceLastStage() {
    return g_lastStage;
}

void guestViewTraceStackCheckFailure(uintptr_t caller) {
    if (!g_enabled || g_progressPath == nullptr || g_checkpointInProgress) {
        return;
    }

    const uintptr_t currentTpidrEl0 = readTpidrEl0();
    uint64_t currentCanary = 0;
    if (currentTpidrEl0 == g_traceTpidrEl0 && g_traceCanaryReadable) {
        currentCanary = readGuestCanary(currentTpidrEl0);
    }
    unsigned int stage = 35;
    const char* state = "tls-same-canary-same";
    if (currentTpidrEl0 != g_traceTpidrEl0) {
        stage = 36;
        state = "tls-changed";
    }
    else if (!g_traceCanaryReadable || currentCanary != g_traceCanary) {
        stage = 37;
        state = "tls-same-canary-changed";
    }

    char phase[64]{};
    const int written = __builtin_snprintf(
        phase, sizeof(phase), "view-stack-chk-fail-%s", state);
    if (written > 0 && static_cast<unsigned int>(written) < sizeof(phase)) {
        checkpointPhase(phase, stage,
                        static_cast<unsigned long long>(caller));
    }
}

GuestViewGlStats guestViewGlStats() {
    return g_glStats;
}

void resetGuestViewGlStats() {
    g_glStats = {};
}

static bool blitSceneDepthFromFbo(GLuint srcFbo, GLuint& dstFbo, GLuint& dstTex,
                                  int& dstW, int& dstH, int wantW, int wantH,
                                  const char* tag, bool& loggedFlag);
static bool captureCockpitAlphaMaskFromFbo(GLuint srcFbo, int wantW, int wantH,
                                           bool mergeWithNearCar, bool allowLog);
static void markActiveCubeFboProxyDirty();

void guestViewTracedGlClear(GLbitfield mask) {
    noteGlCallWithoutContext("glClear",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.clears;
    }
    if (!g_hostBinding) {
        markActiveCubeFboProxyDirty();
    }
    if (!g_hostBinding && g_captureSceneDepth &&
        (mask & GL_DEPTH_BUFFER_BIT) != 0 &&
        !g_sceneFinalBlitted) {
        // Ignore sub-rectangle scissored clears (e.g. 1/4-res bottom-left
        // auxiliary pass or HUD widget clears) so they never reset or hijack
        // g_sceneCaptureFbo.
        bool subRectScissor = false;
        if (::glIsEnabled(GL_SCISSOR_TEST)) {
            GLint sc[4] = {0, 0, 0, 0};
            ::glGetIntegerv(GL_SCISSOR_BOX, sc);
            subRectScissor =
                (sc[0] > 0 || sc[1] > 0 ||
                 sc[2] < static_cast<GLint>(g_liveViewportW) ||
                 sc[3] < static_cast<GLint>(g_liveViewportH));
        }
        if (!subRectScissor) {
            const unsigned total3d =
                g_sceneCarDraws + g_sceneWorldDraws + g_sceneGeneric3dDraws;
            if (g_sceneCaptureArmed &&
                g_lastActiveDrawFbo == g_sceneCaptureFbo &&
                total3d >= 10u) {
                // Full-screen 3D scene already drew into this FBO: snapshot its
                // depth BEFORE a second clear on the same FBO can wipe it.
                g_sceneFinalBlitted = blitSceneDepthFromFbo(
                    g_sceneCaptureFbo, g_liveDepthFbo, g_liveDepthTex,
                    g_liveDepthW, g_liveDepthH,
                    g_sceneCaptureW, g_sceneCaptureH,
                    "scene-depth-blit", g_loggedSceneDepthBlit);
            } else if (total3d < 10u &&
                       g_liveViewportW == static_cast<uint32_t>(rr3::gfxRealSurfaceWidth()) &&
                       g_liveViewportH == static_cast<uint32_t>(rr3::gfxRealSurfaceHeight()) &&
                       g_liveViewportW >= 640u && g_liveViewportH >= 360u) {
                // Allow both offscreen HDR FBO and direct FBO 0 fallback.
                g_sceneCaptureArmed = true;
                g_sceneCaptureFbo = g_lastActiveDrawFbo;
                g_sceneCaptureW = static_cast<int>(g_liveViewportW);
                g_sceneCaptureH = static_cast<int>(g_liveViewportH);
                g_sceneCarDraws = 0;
                g_sceneInteriorDraws = 0;
                g_sceneWorldDraws = 0;
                g_sceneGeneric3dDraws = 0;
                g_sceneCockpitBlitted = false;
                g_sceneCockpitExtMerged = false;
                g_sceneFinalBlitted = false;
            }
        }
    }
    ::glClear(mask);
}

void guestViewTracedGlDrawArrays(GLenum mode, GLint first, GLsizei count) {
    noteGlCallWithoutContext("glDrawArrays",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.drawArrays;
        g_glStats.lastDrawMode = mode;
        g_glStats.lastDrawElementsCount = static_cast<uint32_t>(count);
        // DID THIS DRAW LAND IN THE PORT'S OFFSCREEN TARGET?  See the note
        // in guestViewTracedGlDrawElements: the port's blit may only scale a
        // target the guest actually drew into.
        {
            const uint32_t offscreen = guestViewOffscreenTargetFbo();
            if (offscreen != 0 &&
                g_glStats.lastBoundFramebuffer == static_cast<GLuint>(offscreen)) {
                ++g_glStats.drawsIntoOffscreenTarget;
            }
        }
        // The arguments, not just the tally. With flr=1 (archive
        // 20261012-021130-flr1) the guest draws 46,630 times -- about two per
        // presented frame -- and the full-buffer readback is a single flat
        // colour, RGB(13,31,89), identical at all five probe points. "It draws"
        // has stopped being informative; "what does it draw" is the question.
        //
        // mode/count separate the two worlds: a 4-vertex triangle strip is a
        // fullscreen quad and means "background only"; a few thousand vertices
        // means real geometry is being submitted and the problem is downstream
        // (blend, depth, texture, or the vertex buffer it is reading).
        if (g_glStats.drawArrays <= 6 ||
            (rr3::gfxPerCallLog() && g_glStats.drawArrays % 4096 == 0)) {
            GLint tex = -1;
            GLint prog = -1;
            ::glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
            ::glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
            // The bound texture's dimensions, because "it draws 46,690 times"
            // has stopped being informative and the framebuffer is a single
            // flat colour (rgb 13,31,89 at every probe point). A quad with a
            // real 2D texture would show that texture. A uniform fill is what a
            // 1x1 texture, an uncompressed-but-empty texture, or a texture that
            // was never uploaded all look like -- and the host's own counters
            // already say 34 textures were generated, so WHICH one this quad
            // samples is the question, not whether textures exist.
            // This portlib's <GLES2/gl2.h> declares neither glGetTexLevelParameteriv nor
        // GL_TEXTURE_WIDTH/HEIGHT, and pulling in <GLES3/gl3.h> for two enum
        // values is not worth the header fight. Resolve the entry point the
        // same way guest_view_probe.cpp resolves glBlitFramebuffer.
        using PFNGetTexLevel = void (*)(GLenum, GLint, GLenum, GLint*);
        static PFNGetTexLevel getTexLevel = nullptr;
        static bool getTexLevelResolved = false;
        if (!getTexLevelResolved) {
            getTexLevelResolved = true;
            getTexLevel = reinterpret_cast<PFNGetTexLevel>(
                eglGetProcAddress("glGetTexLevelParameteriv"));
        }
        GLint tw = -1;
        GLint th = -1;
        if (tex > 0 && getTexLevel != nullptr) {
            static constexpr GLenum kTexWidth = 0x1000;   // ES2 GL_TEXTURE_WIDTH
            static constexpr GLenum kTexHeight = 0x1001;  // ES2 GL_TEXTURE_HEIGHT
            getTexLevel(GL_TEXTURE_2D, 0, kTexWidth, &tw);
            getTexLevel(GL_TEXTURE_2D, 0, kTexHeight, &th);
        }
            char diag[288];
            __builtin_snprintf(diag, sizeof(diag),
                "drawArrays #%u mode=0x%x first=%d count=%d tex=%d texWH=%dx%d"
                " prog=%d vp=%u,%u,%u,%u fbo=%u",
                g_glStats.drawArrays, mode, first, count, tex, tw, th, prog,
                g_glStats.lastViewport[0], g_glStats.lastViewport[1],
                g_glStats.lastViewport[2], g_glStats.lastViewport[3],
                g_glStats.lastBoundFramebuffer);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "draw-detail", 249, 0, diag);
        }
    }
    if (!g_hostBinding) {
        markActiveCubeFboProxyDirty();
        static const bool kBenchScissor1x1 = rr3::gfxBenchScissor1x1();
        if (__builtin_expect(kBenchScissor1x1, 0)) {
            static bool s_loggedScissor1x1 = false;
            if (!s_loggedScissor1x1) {
                s_loggedScissor1x1 = true;
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "bench-control", 1, 0,
                                    "mode=scissor_1x1 enabled=1 scope=guest_draws");
            }
            ::glEnable(GL_SCISSOR_TEST);
            ::glScissor(0, 0, 1, 1);
        }
    }
    ::glDrawArrays(mode, first, count);
}

void guestViewTracedGlDrawElements(GLenum mode, GLsizei count, GLenum type,
                                   const void* indices) {
    noteGlCallWithoutContext("glDrawElements",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.drawElements;
        g_glStats.lastDrawMode = mode;
        g_glStats.lastDrawElementsCount = static_cast<uint32_t>(count);
        // DID THIS DRAW LAND IN THE PORT'S OFFSCREEN TARGET?
        //
        // The port's blit scales that target into the window, so it may only
        // run when the guest really drew into it this frame.  Otherwise the
        // blit copies a stale or cleared target over the picture the guest
        // drew into the window -- which is exactly what made the screen go
        // flat in q76 and q78.
        {
            const uint32_t offscreen = guestViewOffscreenTargetFbo();
            if (offscreen != 0 &&
                g_glStats.lastBoundFramebuffer == static_cast<GLuint>(offscreen)) {
                ++g_glStats.drawsIntoOffscreenTarget;
            }
        }
        if (g_glStats.drawElements <= 8) {
            guestViewWideLog("drawElements",
                             (static_cast<unsigned long long>(mode) << 32) |
                                 static_cast<unsigned>(count),
                             static_cast<unsigned long long>(type));
        }
    }
    if (!g_hostBinding) {
        markActiveCubeFboProxyDirty();
    }
    if (!g_hostBinding && g_captureSceneDepth && g_sceneCaptureArmed &&
        g_lastActiveDrawFbo == g_sceneCaptureFbo) {
        const bool wantCockpitMask = g_captureCockpitMask;
        const uint8_t fam = rr3::gfxProgramShaderFamily(g_liveGuestProgram);
        if (fam == 5u) {
            // Stage 1: CarInterior (dash/wheel/console) is unconditionally masked.
            ++g_sceneInteriorDraws;
            ++g_sceneCarDraws;
        } else if (fam == 1u || fam == 9u) {
            if (fam == 1u && wantCockpitMask && !g_sceneCockpitBlitted &&
                g_sceneInteriorDraws > 0u) {
                g_sceneCockpitBlitted = captureCockpitAlphaMaskFromFbo(
                    g_sceneCaptureFbo, g_sceneCaptureW, g_sceneCaptureH, false, false);
            }
            ++g_sceneCarDraws;
        } else if (fam == 2u || fam == 4u || fam == 6u) {
            if (wantCockpitMask && g_sceneInteriorDraws > 0u) {
                if (!g_sceneCockpitBlitted) {
                    g_sceneCockpitBlitted = captureCockpitAlphaMaskFromFbo(
                        g_sceneCaptureFbo, g_sceneCaptureW, g_sceneCaptureH, false, true);
                } else if (!g_sceneCockpitExtMerged &&
                           g_sceneCarDraws > g_sceneInteriorDraws) {
                    // Stage 2: Union near-camera fam==1 cabin trim (A-pillars,
                    // roof header, side mirror housings) right before world draws
                    // so cars with exterior-slot A-pillars (e.g. SU7 Ultra) have
                    // zero rain streak bleed while keeping opponent cars unmasked!
                    g_sceneCockpitExtMerged = captureCockpitAlphaMaskFromFbo(
                        g_sceneCaptureFbo, g_sceneCaptureW, g_sceneCaptureH, true, true);
                }
            }
            ++g_sceneWorldDraws;
        } else if (count >= 12 && !g_sceneFinalBlitted &&
                   (g_sceneCarDraws + g_sceneWorldDraws + g_sceneGeneric3dDraws) < 10u &&
                   static_cast<int>(g_liveViewportW) == g_sceneCaptureW &&
                   static_cast<int>(g_liveViewportH) == g_sceneCaptureH) {
            // Count 3D depth-writing geometry even when Next Shaders are OFF
            // (fam == 0) so early depth snapshot never skips!
            GLboolean depthMask = GL_FALSE;
            if (::glIsEnabled(GL_DEPTH_TEST)) {
                ::glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
            }
            if (depthMask == GL_TRUE) {
                ++g_sceneGeneric3dDraws;
            }
        }
    }
    if (!g_hostBinding) {
        static const bool kBenchScissor1x1 = rr3::gfxBenchScissor1x1();
        if (__builtin_expect(kBenchScissor1x1, 0)) {
            static bool s_loggedScissor1x1 = false;
            if (!s_loggedScissor1x1) {
                s_loggedScissor1x1 = true;
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "bench-control", 1, 0,
                                    "mode=scissor_1x1 enabled=1 scope=guest_draws");
            }
            ::glEnable(GL_SCISSOR_TEST);
            ::glScissor(0, 0, 1, 1);
        }
    }
    ::glDrawElements(mode, count, type, indices);
}

struct CubeTexMeta {
    GLuint tex{0};
    GLsizei w{0};
    GLsizei h{0};
    GLint internalformat{GL_RGBA};
    GLenum format{GL_RGBA};
    GLenum type{GL_UNSIGNED_BYTE};
};
constexpr size_t kMaxCubeTexMeta = 32;
CubeTexMeta g_cubeTexMeta[kMaxCubeTexMeta]{};
size_t g_cubeTexMetaCount = 0;

struct CubeFboProxy {
    GLuint fbo{0};
    GLuint cubeTex{0};
    GLenum faceTarget{0};
    GLuint proxyTex{0};
    GLsizei w{0};
    GLsizei h{0};
    GLint intFmt{GL_RGBA};
    bool active{false};
    bool dirty{false};
};
constexpr size_t kMaxCubeFboProxy = 128;
CubeFboProxy g_cubeFboProxies[kMaxCubeFboProxy]{};
size_t g_cubeFboProxyCount = 0;
CubeFboProxy* g_activeCubeProxy = nullptr;

static void markActiveCubeFboProxyDirty() {
    if (g_activeCubeProxy != nullptr && g_activeCubeProxy->active &&
        g_activeCubeProxy->fbo == g_lastActiveDrawFbo) {
        g_activeCubeProxy->dirty = true;
    }
}

static bool blitSceneDepthFromFbo(GLuint srcFbo, GLuint& dstFbo, GLuint& dstTex,
                                  int& dstW, int& dstH, int wantW, int wantH,
                                  const char* tag, bool& loggedFlag) {
    if (wantW <= 0 || wantH <= 0) {
        return false;
    }
    using PFNBlitFbo = void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint,
                                GLbitfield, GLenum);
    static PFNBlitFbo s_blit = nullptr;
    static bool s_blitResolved = false;
    if (!s_blitResolved) {
        s_blitResolved = true;
        s_blit = reinterpret_cast<PFNBlitFbo>(eglGetProcAddress("glBlitFramebuffer"));
    }
    if (s_blit == nullptr) {
        return false;
    }

    static constexpr GLenum kGlReadFramebuffer = 0x8CA8;
    static constexpr GLenum kGlDrawFramebuffer = 0x8CA9;
    static constexpr GLenum kGlReadFramebufferBinding = 0x8CAA;
    static constexpr GLenum kGlDrawFramebufferBinding = 0x8CA6;
    static constexpr GLenum kGlDepth24Stencil8 = 0x88F0;
    static constexpr GLenum kGlDepthStencil = 0x84F9;
    static constexpr GLenum kGlUnsignedInt248 = 0x84FA;
    static constexpr GLenum kGlDepthStencilAttachment = 0x821A;

    const bool prevHost = g_hostBinding;
    g_hostBinding = true;

    GLint prevReadFbo = 0;
    GLint prevDrawFbo = 0;
    GLint prevTex2D = 0;
    ::glGetIntegerv(kGlReadFramebufferBinding, &prevReadFbo);
    ::glGetIntegerv(kGlDrawFramebufferBinding, &prevDrawFbo);
    ::glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex2D);
    const GLboolean hadScissor = ::glIsEnabled(GL_SCISSOR_TEST);

    if (dstFbo == 0) {
        ::glGenFramebuffers(1, &dstFbo);
    }
    if (dstTex == 0) {
        ::glGenTextures(1, &dstTex);
    }
    bool ready = (dstW == wantW && dstH == wantH && dstFbo != 0 && dstTex != 0);
    if (!ready) {
        ::glBindTexture(GL_TEXTURE_2D, dstTex);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        ::glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(kGlDepth24Stencil8),
                       wantW, wantH, 0, kGlDepthStencil, kGlUnsignedInt248, nullptr);
        ::glBindFramebuffer(kGlDrawFramebuffer, dstFbo);
        ::glFramebufferTexture2D(kGlDrawFramebuffer, kGlDepthStencilAttachment,
                                 GL_TEXTURE_2D, dstTex, 0);
        const GLenum st = ::glCheckFramebufferStatus(kGlDrawFramebuffer);
        ready = (st == GL_FRAMEBUFFER_COMPLETE);
        if (ready) {
            dstW = wantW;
            dstH = wantH;
        }
        if (!loggedFlag) {
            char det[192];
            std::snprintf(det, sizeof(det),
                          "init srcFbo=%u dstFbo=%u dstTex=%u size=%dx%d status=0x%x ready=%d",
                          srcFbo, dstFbo, dstTex, wantW, wantH,
                          static_cast<unsigned>(st), ready ? 1 : 0);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                tag, dstTex, st, det);
        }
    }

    bool ok = false;
    if (ready) {
        if (hadScissor) ::glDisable(GL_SCISSOR_TEST);
        ::glBindFramebuffer(kGlReadFramebuffer, srcFbo);
        ::glBindFramebuffer(kGlDrawFramebuffer, dstFbo);
        const bool checkErr = !loggedFlag;
        if (checkErr) {
            while (::glGetError() != GL_NO_ERROR) {}
        }
        s_blit(0, 0, wantW, wantH, 0, 0, wantW, wantH, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        const GLenum err = checkErr ? ::glGetError() : GL_NO_ERROR;
        ok = (err == GL_NO_ERROR);
        if (!loggedFlag) {
            loggedFlag = true;
            char det[192];
            std::snprintf(det, sizeof(det),
                          "blit srcFbo=%u -> dstTex=%u size=%dx%d err=0x%x ok=%d carD=%u worldD=%u",
                          srcFbo, dstTex, wantW, wantH, static_cast<unsigned>(err),
                          ok ? 1 : 0, g_sceneCarDraws, g_sceneWorldDraws);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                tag, dstTex, err, det);
        }
        if (hadScissor) ::glEnable(GL_SCISSOR_TEST);
    }

    ::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex2D));
    ::glBindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(prevReadFbo));
    ::glBindFramebuffer(kGlDrawFramebuffer, static_cast<GLuint>(prevDrawFbo));
    g_hostBinding = prevHost;
    return ok;
}

static bool captureCockpitAlphaMaskFromFbo(GLuint srcFbo, int wantW, int wantH,
                                           bool mergeWithNearCar, bool allowLog) {
    if (wantW <= 0 || wantH <= 0) {
        return false;
    }
    using PFNBlitFbo = void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint,
                                GLbitfield, GLenum);
    static PFNBlitFbo s_blit = nullptr;
    static bool s_blitResolved = false;
    if (!s_blitResolved) {
        s_blitResolved = true;
        s_blit = reinterpret_cast<PFNBlitFbo>(eglGetProcAddress("glBlitFramebuffer"));
    }
    if (s_blit == nullptr) {
        return false;
    }

    static constexpr GLenum kGlReadFramebuffer = 0x8CA8;
    static constexpr GLenum kGlDrawFramebuffer = 0x8CA9;
    static constexpr GLenum kGlReadFramebufferBinding = 0x8CAA;
    static constexpr GLenum kGlDrawFramebufferBinding = 0x8CA6;

    const bool prevHost = g_hostBinding;
    g_hostBinding = true;

    // Save ALL guest GL state before executing our alpha-only depth-tested mask quads.
    GLint prevProg = 0, prevArrBuf = 0, prevElemBuf = 0;
    GLint prevReadFbo = 0, prevDrawFbo = 0, prevTex2D = 0, prevActiveTex = GL_TEXTURE0;
    GLint prevBlendSrcRgb = GL_ONE, prevBlendDstRgb = GL_ZERO;
    GLint prevBlendSrcA = GL_ONE, prevBlendDstA = GL_ZERO;
    GLint prevVp[4] = {0, 0, 0, 0};
    GLint prevDepthFunc = GL_LESS;
    GLfloat prevDepthRange[2] = {0.0f, 1.0f};
    GLfloat clearDepthVal = 0.0f;
    GLboolean prevColorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    GLboolean prevDepthMask = GL_TRUE;
    const GLboolean hadDepth = ::glIsEnabled(GL_DEPTH_TEST);
    const GLboolean hadBlend = ::glIsEnabled(GL_BLEND);
    const GLboolean hadScissor = ::glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean hadCull = ::glIsEnabled(GL_CULL_FACE);
    const GLboolean hadStencil = ::glIsEnabled(GL_STENCIL_TEST);

    ::glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    ::glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevArrBuf);
    ::glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prevElemBuf);
    ::glGetIntegerv(kGlReadFramebufferBinding, &prevReadFbo);
    ::glGetIntegerv(kGlDrawFramebufferBinding, &prevDrawFbo);
    ::glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTex);
    ::glActiveTexture(GL_TEXTURE0);
    ::glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex2D);
    ::glGetIntegerv(GL_BLEND_SRC_RGB, &prevBlendSrcRgb);
    ::glGetIntegerv(GL_BLEND_DST_RGB, &prevBlendDstRgb);
    ::glGetIntegerv(GL_BLEND_SRC_ALPHA, &prevBlendSrcA);
    ::glGetIntegerv(GL_BLEND_DST_ALPHA, &prevBlendDstA);
    ::glGetIntegerv(GL_VIEWPORT, prevVp);
    ::glGetIntegerv(GL_DEPTH_FUNC, &prevDepthFunc);
    ::glGetFloatv(GL_DEPTH_RANGE, prevDepthRange);
    ::glGetFloatv(GL_DEPTH_CLEAR_VALUE, &clearDepthVal);
    ::glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);
    ::glGetBooleanv(GL_DEPTH_WRITEMASK, &prevDepthMask);

    GLint a0En = 0, a0Size = 0, a0Type = GL_FLOAT, a0Norm = 0, a0Stride = 0, a0Buf = 0;
    void* a0Ptr = nullptr;
    ::glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &a0En);
    ::glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &a0Size);
    ::glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &a0Type);
    ::glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &a0Norm);
    ::glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &a0Stride);
    ::glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &a0Buf);
    ::glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &a0Ptr);

    // One-time compile of trivial fullscreen alpha-mask & alpha-merge shaders & VBO
    if (g_cockpitMaskProg == 0) {
        static const char* kVs =
            "attribute highp vec2 aPos;\n"
            "uniform highp float uZ;\n"
            "void main() { gl_Position = vec4(aPos, uZ, 1.0); }\n";
        static const char* kFs =
            "precision mediump float;\n"
            "uniform mediump float uA;\n"
            "void main() { gl_FragColor = vec4(0.0, 0.0, 0.0, uA); }\n";
        const GLuint vs = ::glCreateShader(GL_VERTEX_SHADER);
        const GLuint fs = ::glCreateShader(GL_FRAGMENT_SHADER);
        ::glShaderSource(vs, 1, &kVs, nullptr);
        ::glCompileShader(vs);
        ::glShaderSource(fs, 1, &kFs, nullptr);
        ::glCompileShader(fs);
        const GLuint pr = ::glCreateProgram();
        ::glAttachShader(pr, vs);
        ::glAttachShader(pr, fs);
        ::glBindAttribLocation(pr, 0, "aPos");
        ::glLinkProgram(pr);
        ::glDeleteShader(vs);
        ::glDeleteShader(fs);
        GLint linked = 0;
        ::glGetProgramiv(pr, GL_LINK_STATUS, &linked);
        if (linked == GL_TRUE) {
            g_cockpitMaskProg = pr;
            g_cockpitMaskLocZ = ::glGetUniformLocation(pr, "uZ");
            g_cockpitMaskLocA = ::glGetUniformLocation(pr, "uA");
        } else {
            ::glDeleteProgram(pr);
        }
    }
    if (mergeWithNearCar && g_cockpitMergeProg == 0) {
        static const char* kMVs =
            "attribute highp vec2 aPos;\n"
            "varying highp vec2 vUv;\n"
            "void main() { vUv = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
        static const char* kMFs =
            "precision mediump float;\n"
            "varying highp vec2 vUv;\n"
            "uniform sampler2D uTex;\n"
            "void main() { gl_FragColor = vec4(0.0, 0.0, 0.0, texture2D(uTex, vUv).a); }\n";
        const GLuint vs = ::glCreateShader(GL_VERTEX_SHADER);
        const GLuint fs = ::glCreateShader(GL_FRAGMENT_SHADER);
        ::glShaderSource(vs, 1, &kMVs, nullptr);
        ::glCompileShader(vs);
        ::glShaderSource(fs, 1, &kMFs, nullptr);
        ::glCompileShader(fs);
        const GLuint pr = ::glCreateProgram();
        ::glAttachShader(pr, vs);
        ::glAttachShader(pr, fs);
        ::glBindAttribLocation(pr, 0, "aPos");
        ::glLinkProgram(pr);
        ::glDeleteShader(vs);
        ::glDeleteShader(fs);
        GLint linked = 0;
        ::glGetProgramiv(pr, GL_LINK_STATUS, &linked);
        if (linked == GL_TRUE) {
            g_cockpitMergeProg = pr;
            g_cockpitMergeLocTex = ::glGetUniformLocation(pr, "uTex");
        } else {
            ::glDeleteProgram(pr);
        }
    }
    if (g_cockpitMaskVbo == 0) {
        static const float kQ[8] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
        ::glGenBuffers(1, &g_cockpitMaskVbo);
        ::glBindBuffer(GL_ARRAY_BUFFER, g_cockpitMaskVbo);
        ::glBufferData(GL_ARRAY_BUFFER, sizeof(kQ), kQ, GL_STATIC_DRAW);
    }

    // Ensure RGBA8 destination FBO/texture for hardware-resolved cockpit alpha mask
    if (g_cockpitDepthFbo == 0) {
        ::glGenFramebuffers(1, &g_cockpitDepthFbo);
    }
    if (g_cockpitDepthTex == 0) {
        ::glGenTextures(1, &g_cockpitDepthTex);
    }
    bool ready = (g_cockpitDepthW == wantW && g_cockpitDepthH == wantH &&
                  g_cockpitMaskProg != 0 && g_cockpitMaskVbo != 0 &&
                  g_cockpitDepthFbo != 0 && g_cockpitDepthTex != 0);
    if (!ready && g_cockpitMaskProg != 0 && g_cockpitMaskVbo != 0) {
        ::glBindTexture(GL_TEXTURE_2D, g_cockpitDepthTex);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, wantW, wantH, 0,
                       GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        ::glBindFramebuffer(kGlDrawFramebuffer, g_cockpitDepthFbo);
        ::glFramebufferTexture2D(kGlDrawFramebuffer, GL_COLOR_ATTACHMENT0,
                                 GL_TEXTURE_2D, g_cockpitDepthTex, 0);
        const GLenum st = ::glCheckFramebufferStatus(kGlDrawFramebuffer);
        ready = (st == GL_FRAMEBUFFER_COMPLETE);
        if (ready) {
            g_cockpitDepthW = wantW;
            g_cockpitDepthH = wantH;
        }
    }

    bool ok = false;
    if (ready && (!mergeWithNearCar || g_cockpitMergeProg != 0)) {
        ::glBindFramebuffer(kGlDrawFramebuffer, srcFbo);
        ::glViewport(0, 0, wantW, wantH);
        ::glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
        ::glDepthMask(GL_FALSE);
        ::glEnable(GL_DEPTH_TEST);
        ::glDisable(GL_BLEND);
        ::glDisable(GL_SCISSOR_TEST);
        ::glDisable(GL_CULL_FACE);
        ::glDisable(GL_STENCIL_TEST);
        ::glDepthRangef(0.0f, 1.0f);

        ::glUseProgram(g_cockpitMaskProg);
        ::glBindBuffer(GL_ARRAY_BUFFER, g_cockpitMaskVbo);
        ::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        ::glEnableVertexAttribArray(0);
        ::glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, nullptr);

        const bool revClear = (clearDepthVal < 0.5f);
        if (!mergeWithNearCar) {
            // Stage 1: Stamp alpha=1.0 on ALL fam==5 interior geometry (bufDepth != clearZ)
            // and alpha=0.0 on untouched window/sky openings.
            ::glDepthFunc(GL_ALWAYS);
            if (g_cockpitMaskLocZ >= 0) ::glUniform1f(g_cockpitMaskLocZ, 0.0f);
            if (g_cockpitMaskLocA >= 0) ::glUniform1f(g_cockpitMaskLocA, 1.0f);
            ::glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            ::glDepthFunc(revClear ? GL_GREATER : GL_LESS);
            if (g_cockpitMaskLocZ >= 0) ::glUniform1f(g_cockpitMaskLocZ, revClear ? -0.9998f : 0.9998f);
            if (g_cockpitMaskLocA >= 0) ::glUniform1f(g_cockpitMaskLocA, 0.0f);
            ::glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        } else {
            // Stage 2: Union near-camera fam==1 cabin trim (A-pillars, roof header,
            // side mirror housings) with Stage 1's fam==5 interior mask BEFORE world draws!
            // Under glDepthRangef(0,1), winZ = 0.018 => uZ = -0.964 (Reversed-Z):
            //   GL_LESS passes iff 0.018 < bufDepth (closer than ~2m; rejects sky 0.0 & AI cars >= 4.5m!).
            ::glDepthFunc(GL_ALWAYS);
            if (g_cockpitMaskLocZ >= 0) ::glUniform1f(g_cockpitMaskLocZ, 0.0f);
            if (g_cockpitMaskLocA >= 0) ::glUniform1f(g_cockpitMaskLocA, 0.0f);
            ::glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            ::glDepthFunc(revClear ? GL_LESS : GL_GREATER);
            if (g_cockpitMaskLocZ >= 0) ::glUniform1f(g_cockpitMaskLocZ, revClear ? -0.964f : 0.964f);
            if (g_cockpitMaskLocA >= 0) ::glUniform1f(g_cockpitMaskLocA, 1.0f);
            ::glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            // Additive alpha-only union with Stage 1 fam==5 interior mask stored in g_cockpitDepthTex!
            ::glDisable(GL_DEPTH_TEST);
            ::glEnable(GL_BLEND);
            ::glBlendFunc(GL_ONE, GL_ONE);
            ::glUseProgram(g_cockpitMergeProg);
            ::glActiveTexture(GL_TEXTURE0);
            ::glBindTexture(GL_TEXTURE_2D, g_cockpitDepthTex);
            if (g_cockpitMergeLocTex >= 0) ::glUniform1i(g_cockpitMergeLocTex, 0);
            ::glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            ::glDisable(GL_BLEND);
        }

        // Step 2: Resolve/copy srcFbo RGBA8 color+alpha -> g_cockpitDepthTex (plain GL_RGBA8!)
        ::glBindFramebuffer(kGlReadFramebuffer, srcFbo);
        ::glBindFramebuffer(kGlDrawFramebuffer, g_cockpitDepthFbo);
        const bool checkErr = (allowLog && !g_loggedCockpitDepthBlit);
        if (checkErr) {
            while (::glGetError() != GL_NO_ERROR) {}
        }
        s_blit(0, 0, wantW, wantH, 0, 0, wantW, wantH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        const GLenum err = checkErr ? ::glGetError() : GL_NO_ERROR;
        ok = (err == GL_NO_ERROR);

        if (checkErr) {
            g_loggedCockpitDepthBlit = true;
            ::glBindFramebuffer(kGlReadFramebuffer, g_cockpitDepthFbo);
            auto readA = [&](float ux, float uy) -> int {
                uint8_t px[4] = {0, 0, 0, 0};
                const int x = static_cast<int>(ux * static_cast<float>(wantW - 1));
                const int y = static_cast<int>(uy * static_cast<float>(wantH - 1));
                ::glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
                return static_cast<int>(px[3]);
            };
            const int aWheel = readA(0.50f, 0.15f);
            const int aDash = readA(0.25f, 0.28f);
            const int aPillar = readA(0.77f, 0.65f);
            const int aMirror = readA(0.10f, 0.88f);
            const int aMidWin = readA(0.50f, 0.50f);
            const int aSky = readA(0.50f, 0.72f);
            const int aHill = readA(0.92f, 0.58f);
            char det[288];
            std::snprintf(det, sizeof(det),
                          "srcFbo=%u dstTex=%u size=%dx%d err=0x%x clearZ=%.2f df=0x%x carD=%u stage=%d "
                          "alpha[wheel=%d dash=%d pillar=%d mirror=%d mid=%d sky=%d hill=%d]",
                          srcFbo, g_cockpitDepthTex, wantW, wantH, static_cast<unsigned>(err),
                          static_cast<double>(clearDepthVal), static_cast<unsigned>(prevDepthFunc),
                          g_sceneCarDraws, mergeWithNearCar ? 2 : 1,
                          aWheel, aDash, aPillar, aMirror, aMidWin, aSky, aHill);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "cockpit-alpha-mask", g_cockpitDepthTex, err, det);
        }
    }

    // Restore ALL saved guest GL state bit-for-bit!
    ::glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(a0Buf));
    if (a0Size >= 1 && a0Size <= 4) {
        ::glVertexAttribPointer(0, a0Size, static_cast<GLenum>(a0Type),
                                a0Norm ? GL_TRUE : GL_FALSE, a0Stride, a0Ptr);
    }
    if (a0En) ::glEnableVertexAttribArray(0); else ::glDisableVertexAttribArray(0);
    ::glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevArrBuf));
    ::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(prevElemBuf));
    ::glUseProgram(static_cast<GLuint>(prevProg));
    ::glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex2D));
    ::glActiveTexture(static_cast<GLenum>(prevActiveTex));
    ::glBlendFuncSeparate(static_cast<GLenum>(prevBlendSrcRgb),
                          static_cast<GLenum>(prevBlendDstRgb),
                          static_cast<GLenum>(prevBlendSrcA),
                          static_cast<GLenum>(prevBlendDstA));
    ::glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
    ::glDepthMask(prevDepthMask);
    ::glDepthFunc(static_cast<GLenum>(prevDepthFunc));
    ::glDepthRangef(prevDepthRange[0], prevDepthRange[1]);
    if (hadDepth) ::glEnable(GL_DEPTH_TEST); else ::glDisable(GL_DEPTH_TEST);
    if (hadBlend) ::glEnable(GL_BLEND); else ::glDisable(GL_BLEND);
    if (hadScissor) ::glEnable(GL_SCISSOR_TEST); else ::glDisable(GL_SCISSOR_TEST);
    if (hadCull) ::glEnable(GL_CULL_FACE); else ::glDisable(GL_CULL_FACE);
    if (hadStencil) ::glEnable(GL_STENCIL_TEST); else ::glDisable(GL_STENCIL_TEST);
    ::glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    ::glBindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(prevReadFbo));
    ::glBindFramebuffer(kGlDrawFramebuffer, static_cast<GLuint>(prevDrawFbo));
    g_hostBinding = prevHost;
    return ok;
}

void guestViewConfigureSceneDepthCapture(bool enableSceneDepth, bool enableCockpitMask) {
    g_captureSceneDepth = enableSceneDepth;
    g_captureCockpitMask = enableSceneDepth && enableCockpitMask;
    if (!enableSceneDepth) {
        g_sceneCaptureArmed = false;
        g_sceneFinalBlitted = false;
        g_sceneCockpitBlitted = false;
        g_sceneCockpitExtMerged = false;
    } else if (!enableCockpitMask) {
        g_sceneCockpitBlitted = false;
        g_sceneCockpitExtMerged = false;
    }
}

uint32_t guestViewLiveSceneDepthTex() {
    if (!g_sceneFinalBlitted && g_captureSceneDepth && g_sceneCaptureArmed &&
        (g_sceneCarDraws + g_sceneWorldDraws + g_sceneGeneric3dDraws) >= 10u) {
        // Direct FBO 0 fallback (or end-of-frame snapshot if scene FBO stayed
        // bound with untouched 3D depth).
        g_sceneFinalBlitted = blitSceneDepthFromFbo(
            g_sceneCaptureFbo, g_liveDepthFbo, g_liveDepthTex,
            g_liveDepthW, g_liveDepthH, g_sceneCaptureW, g_sceneCaptureH,
            "scene-depth-blit", g_loggedSceneDepthBlit);
    }
    return g_sceneFinalBlitted ? static_cast<uint32_t>(g_liveDepthTex) : 0u;
}

int guestViewLiveSceneDepthWidth() {
    return g_liveDepthW;
}

int guestViewLiveSceneDepthHeight() {
    return g_liveDepthH;
}

uint32_t guestViewCockpitDepthTex() {
    return g_sceneCockpitBlitted ? static_cast<uint32_t>(g_cockpitDepthTex) : 0u;
}

bool guestViewCockpitDepthValid() {
    return g_sceneCockpitBlitted && g_cockpitDepthTex != 0 &&
           g_cockpitDepthW > 0 && g_cockpitDepthH > 0;
}

void guestViewResetFrameDepthState() {
    g_sceneCaptureArmed = false;
    g_sceneFinalBlitted = false;
    g_sceneCockpitBlitted = false;
    g_sceneCockpitExtMerged = false;
    g_sceneCarDraws = 0;
    g_sceneInteriorDraws = 0;
    g_sceneWorldDraws = 0;
    g_sceneGeneric3dDraws = 0;
}

void guestViewReleaseDepthCaptureGl() {
    if (g_liveDepthFbo != 0) {
        ::glDeleteFramebuffers(1, &g_liveDepthFbo);
        g_liveDepthFbo = 0;
    }
    if (g_liveDepthTex != 0) {
        ::glDeleteTextures(1, &g_liveDepthTex);
        g_liveDepthTex = 0;
    }
    if (g_cockpitDepthFbo != 0) {
        ::glDeleteFramebuffers(1, &g_cockpitDepthFbo);
        g_cockpitDepthFbo = 0;
    }
    if (g_cockpitDepthTex != 0) {
        ::glDeleteTextures(1, &g_cockpitDepthTex);
        g_cockpitDepthTex = 0;
    }
    if (g_cockpitMaskProg != 0) {
        ::glDeleteProgram(g_cockpitMaskProg);
        g_cockpitMaskProg = 0;
    }
    if (g_cockpitMergeProg != 0) {
        ::glDeleteProgram(g_cockpitMergeProg);
        g_cockpitMergeProg = 0;
        g_cockpitMergeLocTex = -1;
    }
    if (g_cockpitMaskVbo != 0) {
        ::glDeleteBuffers(1, &g_cockpitMaskVbo);
        g_cockpitMaskVbo = 0;
    }
    g_liveDepthW = 0;
    g_liveDepthH = 0;
    g_cockpitDepthW = 0;
    g_cockpitDepthH = 0;
    g_sceneCaptureArmed = false;
    g_sceneFinalBlitted = false;
    g_sceneCockpitBlitted = false;
    g_sceneCockpitExtMerged = false;
}

void rememberCubeTexMeta(GLuint tex, GLsizei w, GLsizei h,
                         GLint internalformat, GLenum format, GLenum type) {
    if (tex == 0 || w <= 0 || h <= 0) return;
    for (size_t i = 0; i < g_cubeTexMetaCount; ++i) {
        if (g_cubeTexMeta[i].tex == tex) {
            g_cubeTexMeta[i] = {tex, w, h, internalformat, format, type};
            return;
        }
    }
    if (g_cubeTexMetaCount < kMaxCubeTexMeta) {
        g_cubeTexMeta[g_cubeTexMetaCount++] = {tex, w, h, internalformat, format, type};
    }
}

const CubeTexMeta* findCubeTexMeta(GLuint tex) {
    for (size_t i = 0; i < g_cubeTexMetaCount; ++i) {
        if (g_cubeTexMeta[i].tex == tex) return &g_cubeTexMeta[i];
    }
    return nullptr;
}

CubeFboProxy* findCubeFboProxy(GLuint fbo) {
    if (fbo == 0) return nullptr;
    for (size_t i = 0; i < g_cubeFboProxyCount; ++i) {
        if (g_cubeFboProxies[i].fbo == fbo && g_cubeFboProxies[i].active) {
            return &g_cubeFboProxies[i];
        }
    }
    return nullptr;
}

void flushCubeFboProxy(CubeFboProxy& e) {
    if (!e.active || !e.dirty || e.cubeTex == 0 || e.w <= 0 || e.h <= 0) return;
    e.dirty = false;
    static constexpr GLenum kGlReadFramebuffer = 0x8CA8;
    static constexpr GLenum kGlReadFramebufferBinding = 0x8CAA;
    GLint prevReadFbo = 0;
    GLint prevCube = 0;
    ::glGetIntegerv(kGlReadFramebufferBinding, &prevReadFbo);
    ::glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &prevCube);
    const bool prevHost = g_hostBinding;
    g_hostBinding = true;
    ::glBindFramebuffer(kGlReadFramebuffer, e.fbo);
    ::glBindTexture(GL_TEXTURE_CUBE_MAP, e.cubeTex);
    ::glCopyTexSubImage2D(e.faceTarget, 0, 0, 0, 0, 0, e.w, e.h);
    ::glBindTexture(GL_TEXTURE_CUBE_MAP, static_cast<GLuint>(prevCube));
    ::glBindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(prevReadFbo));
    g_hostBinding = prevHost;
}

void guestViewTracedGlTexImage2D(GLenum target, GLint level, GLint internalformat,
                                 GLsizei width, GLsizei height, GLint border,
                                 GLenum format, GLenum type, const void* pixels) {
    noteGlCallWithoutContext("glTexImage2D",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.texImage2D;
        // The size of the texture the guest is creating, against the texture
        // it has bound.  This is how the size of the guest's scene
        // framebuffer is known without asking GL anything.
        guestRememberTextureSize(g_glStats.lastBoundTexture,
                                 static_cast<uint32_t>(width),
                                 static_cast<uint32_t>(height));
        // 512x0 is the broken guest upload (empty atlas slot). Replace with a
        // valid 16x16 fully transparent RGBA(0,0,0,0) image so empty/missing
        // RR3 HUD atlas slots render invisibly instead of solid gray blocks.
        if ((width <= 0 || height <= 0) && pixels == nullptr) {
            width = 16;
            height = 16;
            static const unsigned char kTransparentFill[16 * 16 * 4] = {};
            pixels = kTransparentFill;
            guestViewWideLog("texImage2D-fixup",
                             (static_cast<unsigned long long>(width) << 16) |
                                 static_cast<unsigned>(height),
                             static_cast<unsigned long long>(internalformat));
        }
        else if (g_glStats.texImage2D <= 6) {
            guestViewWideLog("texImage2D",
                             (static_cast<unsigned long long>(width) << 16) |
                                 static_cast<unsigned>(height),
                             static_cast<unsigned long long>(internalformat),
                             pixels != nullptr ? "pixels" : "null");
        }
        // Detect guest mtTextureGL::createErrorTexture (level 0, 64x64 GL_RGBA /
        // GL_UNSIGNED_SHORT_4_4_4_4 0x8033 magenta/black 8x8 checkerboard: pixels
        // alternate 0xF0FF and 0x000F every 8 texels). Only latch g_guestErrorTextureId
        // on the genuine checkerboard so ordinary 64x64 RGBA4444 textures never
        // overwrite it.
        if (level == 0 && width == 64 && height == 64 && type == 0x8033u &&
            pixels != nullptr) {
            const auto* p16 = static_cast<const uint16_t*>(pixels);
            const bool isChecker =
                ((p16[0] == 0xF0FFu && p16[8] == 0x000Fu) ||
                 (p16[0] == 0x000Fu && p16[8] == 0xF0FFu));
            if (isChecker && g_glStats.lastBoundTexture != 0) {
                g_guestErrorTextureId.store(g_glStats.lastBoundTexture,
                                            std::memory_order_relaxed);
            }
            static std::atomic<uint32_t> s_errorTexLogs{0};
            const uint32_t idx =
                s_errorTexLogs.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (idx <= 32u) {
                ServedTextureRecord recent0{};
                ServedTextureRecord recent1{};
                const bool has0 = getRecentServedTexture(0, &recent0);
                const bool has1 = getRecentServedTexture(1, &recent1);
                char detail[384];
                std::snprintf(
                    detail, sizeof(detail),
                    "tex=%u checker=%d p0=0x%04x p8=0x%04x target=0x%x level=%d fmt=0x%x type=0x%x caller=0x%llx "
                    "recent0=\"%.100s\" recent1=\"%.100s\"",
                    g_glStats.lastBoundTexture, isChecker ? 1 : 0,
                    static_cast<unsigned>(p16[0]), static_cast<unsigned>(p16[8]),
                    static_cast<unsigned>(target),
                    static_cast<int>(level), static_cast<unsigned>(format),
                    static_cast<unsigned>(type),
                    static_cast<unsigned long long>(
                        reinterpret_cast<uintptr_t>(__builtin_return_address(0))),
                    has0 ? recent0.path : "-", has1 ? recent1.path : "-");
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "error-tex-upload", idx,
                                    g_glStats.lastBoundTexture, detail);
            }
        }
    }
    // Avoid calling glGetError() twice on every UI/glyph texture upload during
    // menu transitions; verify initial boot uploads, explicit percall logging,
    // or if any upload error has occurred.
    const bool checkErr =
        g_glStats.texImage2D <= 64u ||
        (g_glStats.texUploadFails > 0u &&
         !g_glFailureBudgetSpent.load(std::memory_order_relaxed)) ||
        g_enabled || rr3::gfxPerCallLog();
    if (checkErr) {
        while (::glGetError() != GL_NO_ERROR) {}
    }

    ::glTexImage2D(target, level, internalformat, width, height, border,
                   format, type, pixels);
    if (target >= 0x8515u && target <= 0x851Au && level == 0 && width > 0 && height > 0) {
        GLint boundCube = 0;
        ::glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &boundCube);
        if (boundCube > 0) {
            rememberCubeTexMeta(static_cast<GLuint>(boundCube), width, height,
                                internalformat, format, type);
        }
    }

    if (checkErr) {
        const GLenum err = ::glGetError();
        if (err != GL_NO_ERROR) {
            ++g_glStats.texUploadFails;
            g_glStats.lastTexUploadError = err;
            ServedTextureRecord recent{};
            const bool hasRecent = getRecentServedTexture(0, &recent);
            char details[320];
            std::snprintf(details, sizeof(details),
                          "op=glTexImage2D target=0x%x level=%d internal=0x%x w=%d h=%d fmt=0x%x type=0x%x err=0x%x recent=\"%.110s\"",
                          static_cast<unsigned>(target), static_cast<int>(level),
                          static_cast<unsigned>(internalformat),
                          static_cast<int>(width), static_cast<int>(height),
                          static_cast<unsigned>(format), static_cast<unsigned>(type),
                          static_cast<unsigned>(err),
                          hasRecent ? recent.path : "-");
            reportGlFailure("gl-tex-upload-fail", g_glStats.lastBoundTexture, err, details);
        }
    }
}

void guestViewTracedGlCompressedTexImage2D(GLenum target, GLint level,
                                           GLenum internalformat, GLsizei width,
                                           GLsizei height, GLint border,
                                           GLsizei imageSize, const void* data) {
    noteGlCallWithoutContext("glCompressedTexImage2D",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.compressedTexImage2D;
        // Same as glTexImage2D: the size of the texture being created, so the
        // framebuffer it is attached to has a size that is known without a
        // GL query.
        guestRememberTextureSize(g_glStats.lastBoundTexture,
                                 static_cast<uint32_t>(width),
                                 static_cast<uint32_t>(height));
        if (g_glStats.compressedTexImage2D <= 8) {
            guestViewWideLog("ctexImage2D",
                             (static_cast<unsigned long long>(width) << 16) |
                                 static_cast<unsigned>(height),
                             static_cast<unsigned long long>(internalformat),
                             data != nullptr ? "data" : "null");
        }
    }

    static unsigned s_ctexDiagLines = 0;
    static unsigned s_ctex2kDiagLines = 0;
    constexpr unsigned kMaxCtexDiagLines = 32;
    constexpr unsigned kMaxCtex2kDiagLines = 24;
    ServedTextureRecord recentPre{};
    const bool hasRecentPre = (level == 0) && getRecentServedTexture(0, &recentPre);
    const bool isVehOr2k =
        hasRecentPre &&
        (recentPre.width >= 2048u || recentPre.height >= 2048u ||
         std::strstr(recentPre.path, "/vehicles/") != nullptr ||
         std::strstr(recentPre.path, "/Vehicles/") != nullptr);
    const bool wantDiag = s_ctexDiagLines < kMaxCtexDiagLines;
    const bool want2kDiag =
        (level == 0 && (width >= 2048 || isVehOr2k) && s_ctex2kDiagLines < kMaxCtex2kDiagLines);
    // Check base-level (level == 0) compressed texture uploads once after upload
    // while failure budget remains so zero 3D/car texture upload errors go unseen,
    // without draining glGetError() twice on every mipmap level 1..10.
    const bool drainBefore = wantDiag || want2kDiag || g_enabled || rr3::gfxPerCallLog();
    const bool checkErr =
        drainBefore ||
        (level == 0 && !g_glFailureBudgetSpent.load(std::memory_order_relaxed));

    if (drainBefore) {
        while (::glGetError() != GL_NO_ERROR) {}
    }

    ::glCompressedTexImage2D(target, level, internalformat, width, height,
                             border, imageSize, data);
    if (target == GL_TEXTURE_2D && data != nullptr) {
        liveDashHudOnCompressedTexImage2D(target, level, internalformat,
                                          width, height, imageSize, data,
                                          g_liveBound2DTex);
    }

    const GLenum err = checkErr ? ::glGetError() : GL_NO_ERROR;

    if (wantDiag || want2kDiag) {
        ServedTextureRecord recent{};
        const bool hasRecent = getRecentServedTexture(0, &recent);
        const char* internalStr = "unknown";
        if (internalformat == 0x83f0) internalStr = "DXT1_RGB";
        else if (internalformat == 0x83f1) internalStr = "DXT1_RGBA";
        else if (internalformat == 0x83f2) internalStr = "DXT3_RGBA";
        else if (internalformat == 0x83f3) internalStr = "DXT5_RGBA";
        else if (internalformat == 0x8d64) internalStr = "ETC1_RGB8";

        char detail[320];
        std::snprintf(detail, sizeof(detail),
                      "call=%u level=%d w=%d h=%d size=%d internal=0x%x(%s) err=0x%x "
                      "recent_file=\"%.120s\" recent_fourcc=%.4s recent_dim=%ux%u recent_mips=%u",
                      static_cast<unsigned>(g_glStats.compressedTexImage2D),
                      static_cast<int>(level),
                      static_cast<int>(width), static_cast<int>(height),
                      static_cast<int>(imageSize),
                      static_cast<unsigned>(internalformat), internalStr,
                      static_cast<unsigned>(err),
                      hasRecent ? recent.path : "-",
                      hasRecent ? recent.fourcc : "-",
                      hasRecent ? recent.width : 0,
                      hasRecent ? recent.height : 0,
                      hasRecent ? recent.mips : 0);
        if (wantDiag) {
            ++s_ctexDiagLines;
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "ctex-upload", s_ctexDiagLines,
                                g_glStats.lastBoundTexture, detail);
            if (s_ctexDiagLines == kMaxCtexDiagLines) {
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "ctex-upload", 0, 0, "budget exhausted (32 lines)");
            }
        }
        if (want2kDiag) {
            ++s_ctex2kDiagLines;
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "ctex-2k", s_ctex2kDiagLines,
                                g_glStats.lastBoundTexture, detail);
        }
    }

    if (err != GL_NO_ERROR) {
        ++g_glStats.texUploadFails;
        g_glStats.lastTexUploadError = err;
        ServedTextureRecord recent{};
        const bool hasRecent = getRecentServedTexture(0, &recent);
        char details[320];
        std::snprintf(details, sizeof(details),
                      "op=glCompressedTexImage2D target=0x%x level=%d internal=0x%x w=%d h=%d size=%d err=0x%x recent=\"%.110s\"",
                      static_cast<unsigned>(target), static_cast<int>(level),
                      static_cast<unsigned>(internalformat),
                      static_cast<int>(width), static_cast<int>(height),
                      static_cast<int>(imageSize),
                      static_cast<unsigned>(err),
                      hasRecent ? recent.path : "-");
        reportGlFailure("gl-tex-upload-fail", g_glStats.lastBoundTexture, err, details);
    }
}

void guestViewTracedGlTexSubImage2D(GLenum target, GLint level, GLint xoffset,
                                    GLint yoffset, GLsizei width, GLsizei height,
                                    GLenum format, GLenum type, const void* pixels) {
    noteGlCallWithoutContext("glTexSubImage2D",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    const bool checkErr = g_enabled || rr3::gfxPerCallLog();
    if (checkErr) {
        while (::glGetError() != GL_NO_ERROR) {}
    }

    ::glTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type, pixels);

    if (checkErr) {
        const GLenum err = ::glGetError();
        if (err != GL_NO_ERROR) {
            ++g_glStats.texUploadFails;
            g_glStats.lastTexUploadError = err;
            char details[256];
            std::snprintf(details, sizeof(details),
                          "op=glTexSubImage2D target=0x%x level=%d xoff=%d yoff=%d w=%d h=%d fmt=0x%x type=0x%x err=0x%x",
                          static_cast<unsigned>(target), static_cast<int>(level),
                          static_cast<int>(xoffset), static_cast<int>(yoffset),
                          static_cast<int>(width), static_cast<int>(height),
                          static_cast<unsigned>(format), static_cast<unsigned>(type),
                          static_cast<unsigned>(err));
            reportGlFailure("gl-tex-upload-fail", g_glStats.lastBoundTexture, err, details);
        }
    }
}

void guestViewTracedGlCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset,
                                        GLint yoffset, GLint x, GLint y,
                                        GLsizei width, GLsizei height) {
    noteGlCallWithoutContext("glCopyTexSubImage2D",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    const bool checkErr = g_enabled || rr3::gfxPerCallLog();
    if (checkErr) {
        while (::glGetError() != GL_NO_ERROR) {}
    }

    ::glCopyTexSubImage2D(target, level, xoffset, yoffset, x, y, width, height);

    if (checkErr) {
        const GLenum err = ::glGetError();
        if (err != GL_NO_ERROR) {
            ++g_glStats.texUploadFails;
            g_glStats.lastTexUploadError = err;
            char details[256];
            std::snprintf(details, sizeof(details),
                          "op=glCopyTexSubImage2D target=0x%x level=%d xoff=%d yoff=%d x=%d y=%d w=%d h=%d err=0x%x",
                          static_cast<unsigned>(target), static_cast<int>(level),
                          static_cast<int>(xoffset), static_cast<int>(yoffset),
                          static_cast<int>(x), static_cast<int>(y),
                          static_cast<int>(width), static_cast<int>(height),
                          static_cast<unsigned>(err));
            reportGlFailure("gl-tex-upload-fail", g_glStats.lastBoundTexture, err, details);
        }
    }
}

void guestViewTracedGlBindFramebuffer(GLenum target, GLuint framebuffer) {
    // BEFORE everything else, including the host-binding exclusion below:
    // the question is "did the guest make this call from a thread with no
    // context", and the port's own binds are a separate case (the port's
    // blit has the context).
    noteGlCallWithoutContext("glBindFramebuffer",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    // THE GUEST'S "BIND THE DEFAULT FRAMEBUFFER" MEANS "BIND THE PORT'S
    // TARGET", WHEN THE PORT HAS ONE.
    //
    // MEASURED 2026-11-01 (q76): the guest renders into its own scene
    // framebuffer and composites into the DEFAULT one.  The port bound its
    // target in front of the guest's frame, but the guest's own bind undid
    // that: the composite went to the 1280x720 window, and the port's blit
    // then wiped the window with the target's clear colour.  The window came
    // out empty (one colour, rgba(0,0,0,0)) while the target held the
    // guest's clear colour -- the guest's picture had been painted over.
    //
    // Redirecting the guest's bind is what makes the two agree on ONE
    // framebuffer: the guest composites into the target (a surface of the
    // view size, with the guest's own viewport), and the port scales that
    // into the window.
    //
    // Only GL_FRAMEBUFFER and GL_DRAW_FRAMEBUFFER are redirected.  A READ
    // bind of the default framebuffer must stay the default framebuffer: the
    // guest reading the window back is a different question from the guest
    // drawing into it.
    //
    // The port's own binds are excluded: the port's blit has to reach the
    // real window, and it says so with guestViewSetHostBinding(true).
    static constexpr GLenum kGlFramebuffer = 0x8D40;
    static constexpr GLenum kGlDrawFramebuffer = 0x8CA9;
    GLuint bindFrame = framebuffer;
    bool redirected = false;
    if (!g_hostBinding && framebuffer == 0 &&
        (target == kGlFramebuffer || target == kGlDrawFramebuffer)) {
        const uint32_t offscreen = guestViewOffscreenTargetFbo();
        if (offscreen != 0) {
            bindFrame = offscreen;
            redirected = true;
        }
    }
    if (g_glStatsEnabled) {
        ++g_glStats.bindFramebuffer;
        // THE COMPARISON HAS TO HAPPEN BEFORE THE ASSIGNMENT.
        //
        // MEASURED 2026-11-01: the old order assigned lastBoundFramebuffer
        // first and compared afterwards, so `framebuffer != lastBoundFramebuffer`
        // was ALWAYS false and the log only ever held the first four binds.
        // The conclusion drawn from it -- "the guest binds fb=0 once at
        // start-up and never binds an FBO again" -- was an artefact of the
        // instrument, and it is what the whole offscreen-target design was
        // built on.  A criterion that is always false is a criterion that was
        // never tested.
        const GLuint previous = g_glStats.lastBoundFramebuffer;
        const bool changed = (bindFrame != previous);
        g_glStats.lastBoundFramebuffer = bindFrame;
        if (changed) {
            ++g_glStats.fboBindChanges;
        }
        if (bindFrame != 0) {
            // Remember the guest's scene target and how big it is.  This is
            // the framebuffer the port's present path has to scale, and its
            // size is what decides whether the view is bigger than the
            // screen (a downscale) or smaller (an upscale).
            //
            // THE SIZE COMES FROM A TABLE, NOT FROM A GL QUERY.  The devkitPro
            // GLES2 header has no glGetTexLevelParameteriv and no
            // GL_TEXTURE_WIDTH, and querying a texture's size would mean
            // binding it to a texture unit -- a state change in the middle of
            // the guest's frame.  The guest's own calls already say the
            // answer: it creates the texture (with its size) and then attaches
            // it to the framebuffer.  Two small tables turn that into the
            // framebuffer's size, with no perturbation at all.
            g_glStats.lastNonZeroFramebuffer = bindFrame;
            const uint32_t w = guestFramebufferTextureWidth(bindFrame);
            const uint32_t h = guestFramebufferTextureHeight(bindFrame);
            g_glStats.lastNonZeroFboWidth = w;
            g_glStats.lastNonZeroFboHeight = h;
        }
        // Bounded diagnostic: glCheckFramebufferStatus forces a full GPU
        // pipeline flush, so only probe the first 8 changes unless percall=1.
        if (g_glStats.fboBindChanges <= 8 || rr3::gfxPerCallLog()) {
            GLenum status = GL_NONE;
            if (bindFrame != 0) {
                status = ::glCheckFramebufferStatus(GL_FRAMEBUFFER);
                g_glStats.fboChecks += 1;
                g_glStats.lastFboStatus = status;
                if (status != GL_FRAMEBUFFER_COMPLETE) {
                    ++g_glStats.fboIncomplete;
                }
            }
            char diag[224];
            __builtin_snprintf(diag, sizeof(diag),
                "bindFramebuffer target=0x%x fbo=%u%s status=0x%x vp=%u,%u,%u,%u"
                " sc=%u,%u,%u,%u draws=%u size=%ux%u",
                target, bindFrame, redirected ? "(redirected)" : "",
                status,
                g_glStats.lastViewport[0], g_glStats.lastViewport[1],
                g_glStats.lastViewport[2], g_glStats.lastViewport[3],
                g_glStats.lastScissor[0], g_glStats.lastScissor[1],
                g_glStats.lastScissor[2], g_glStats.lastScissor[3],
                g_glStats.drawArrays,
                g_glStats.lastNonZeroFboWidth, g_glStats.lastNonZeroFboHeight);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "fbo-bind", 249, 0, diag);
        }
    }
    if (!g_hostBinding && (target == kGlFramebuffer || target == kGlDrawFramebuffer)) {
        if (g_captureSceneDepth && g_sceneCaptureArmed &&
            g_lastActiveDrawFbo == g_sceneCaptureFbo &&
            bindFrame != g_sceneCaptureFbo &&
            !g_sceneFinalBlitted &&
            (g_sceneCarDraws + g_sceneWorldDraws + g_sceneGeneric3dDraws) >= 10u) {
            g_sceneFinalBlitted = blitSceneDepthFromFbo(
                g_sceneCaptureFbo, g_liveDepthFbo, g_liveDepthTex,
                g_liveDepthW, g_liveDepthH, g_sceneCaptureW, g_sceneCaptureH,
                "scene-depth-blit", g_loggedSceneDepthBlit);
        }
        if (g_lastActiveDrawFbo != 0 && g_lastActiveDrawFbo != bindFrame) {
            CubeFboProxy* prevProxy = findCubeFboProxy(g_lastActiveDrawFbo);
            if (prevProxy != nullptr && prevProxy->dirty) {
                flushCubeFboProxy(*prevProxy);
            }
        }
        g_lastActiveDrawFbo = bindFrame;
        g_activeCubeProxy = findCubeFboProxy(bindFrame);
    }
    ::glBindFramebuffer(target, bindFrame);
}

void guestViewTracedGlGenFramebuffers(GLsizei n, GLuint* framebuffers) {
    noteGlCallWithoutContext("glGenFramebuffers",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        g_glStats.genFramebuffers += static_cast<uint32_t>(n);
    }
    ::glGenFramebuffers(n, framebuffers);
}

void guestViewTracedGlDeleteFramebuffers(GLsizei n, const GLuint* framebuffers) {
    noteGlCallWithoutContext("glDeleteFramebuffers",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (n > 0 && framebuffers != nullptr) {
        for (GLsizei i = 0; i < n; ++i) {
            const GLuint fbo = framebuffers[i];
            if (fbo == 0) continue;
            guestForgetAttachment(fbo);
            if (g_lastActiveDrawFbo == fbo) {
                g_lastActiveDrawFbo = 0;
                g_activeCubeProxy = nullptr;
            }
            if (g_sceneCaptureArmed && g_sceneCaptureFbo == fbo) {
                g_sceneCaptureArmed = false;
                g_sceneCaptureFbo = 0;
            }
            for (size_t j = 0; j < g_cubeFboProxyCount; ++j) {
                if (g_cubeFboProxies[j].fbo == fbo) {
                    if (g_cubeFboProxies[j].active && g_cubeFboProxies[j].dirty) {
                        flushCubeFboProxy(g_cubeFboProxies[j]);
                    }
                    if (g_activeCubeProxy == &g_cubeFboProxies[j]) {
                        g_activeCubeProxy = nullptr;
                    }
                    g_cubeFboProxies[j].active = false;
                    g_cubeFboProxies[j].dirty = false;
                    g_cubeFboProxies[j].fbo = 0;
                    g_cubeFboProxies[j].cubeTex = 0;
                    break;
                }
            }
        }
    }
    ::glDeleteFramebuffers(n, framebuffers);
}

void guestViewTracedGlFramebufferTexture2D(GLenum target, GLenum attachment,
                                           GLenum textarget, GLuint texture,
                                           GLint level) {
    noteGlCallWithoutContext("glFramebufferTexture2D",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.framebufferTexture2D;
        // WHICH TEXTURE IS ON WHICH FRAMEBUFFER.  Together with the texture
        // sizes this gives the size of the guest's scene framebuffer.
        if (g_glStats.lastBoundFramebuffer != 0) {
            guestRememberAttachment(g_glStats.lastBoundFramebuffer, texture);
        }
    }
    if (attachment == 0x8CE0u && textarget >= 0x8515u && textarget <= 0x851Au &&
        level == 0 && texture != 0) {
        // Mesa 20.1 / deko3d / Eden workaround: rendering directly to cubemap
        // FBO array slices > 0 (faces 1..5) leaves faces 1..5 black (0,0,0),
        // making cockpit rearview & side mirrors pitch black. Render into a
        // standard 2D texture proxy and copy into the cubemap face on unbind
        // OR immediately before switching faceTarget / cubeTex on a reused FBO!
        GLint curFbo = 0;
        if (!g_hostBinding && g_lastActiveDrawFbo != 0) {
            curFbo = static_cast<GLint>(g_lastActiveDrawFbo);
        } else {
            ::glGetIntegerv(GL_FRAMEBUFFER_BINDING, &curFbo);
        }
        if (curFbo > 0) {
            const CubeTexMeta* meta = findCubeTexMeta(texture);
            const GLsizei w = meta != nullptr ? meta->w : 512;
            const GLsizei h = meta != nullptr ? meta->h : 512;
            const GLint intFmt = meta != nullptr ? meta->internalformat : GL_RGBA;
            const GLenum fmt = meta != nullptr ? meta->format : GL_RGBA;
            const GLenum typ = meta != nullptr ? meta->type : GL_UNSIGNED_BYTE;

            CubeFboProxy* slot = nullptr;
            for (size_t i = 0; i < g_cubeFboProxyCount; ++i) {
                if (g_cubeFboProxies[i].fbo == static_cast<GLuint>(curFbo)) {
                    slot = &g_cubeFboProxies[i];
                    break;
                }
            }
            if (slot == nullptr && g_cubeFboProxyCount < kMaxCubeFboProxy) {
                slot = &g_cubeFboProxies[g_cubeFboProxyCount++];
            }
            if (slot != nullptr) {
                // CRITICAL: when RR3 reuses a single FBO across all 6 cubemap
                // faces (0..5), flush the previously rendered face BEFORE
                // overwriting faceTarget / cubeTex or reallocating proxyTex!
                if (slot->active && slot->dirty &&
                    (slot->faceTarget != textarget || slot->cubeTex != texture)) {
                    flushCubeFboProxy(*slot);
                }
                const bool needAlloc =
                    (slot->proxyTex == 0 || slot->w != w || slot->h != h || slot->intFmt != intFmt);
                // Fast-path: proxyTex is ALREADY attached & validated on curFbo —
                // skip redundant glFramebufferTexture2D & pipeline-flushing glCheckFramebufferStatus!
                if (slot->active && !needAlloc) {
                    slot->cubeTex = texture;
                    slot->faceTarget = textarget;
                    slot->dirty = false;
                    if (static_cast<GLuint>(curFbo) == g_lastActiveDrawFbo) {
                        g_activeCubeProxy = slot;
                    }
                    return;
                }
                if (needAlloc) {
                    GLint prev2D = 0;
                    ::glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev2D);
                    if (slot->proxyTex == 0) {
                        ::glGenTextures(1, &slot->proxyTex);
                    }
                    ::glBindTexture(GL_TEXTURE_2D, slot->proxyTex);
                    ::glTexImage2D(GL_TEXTURE_2D, 0, intFmt, w, h, 0, fmt, typ, nullptr);
                    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    ::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev2D));
                }

                ::glFramebufferTexture2D(target, attachment, GL_TEXTURE_2D, slot->proxyTex, 0);
                const GLenum st = ::glCheckFramebufferStatus(GL_FRAMEBUFFER);
                if (st == GL_FRAMEBUFFER_COMPLETE) {
                    slot->fbo = static_cast<GLuint>(curFbo);
                    slot->cubeTex = texture;
                    slot->faceTarget = textarget;
                    slot->w = w;
                    slot->h = h;
                    slot->intFmt = intFmt;
                    slot->active = true;
                    slot->dirty = false;
                    if (static_cast<GLuint>(curFbo) == g_lastActiveDrawFbo) {
                        g_activeCubeProxy = slot;
                    }
                    return;
                }
                slot->active = false;
                if (g_activeCubeProxy == slot) {
                    g_activeCubeProxy = nullptr;
                }
            }
        }
    } else if (attachment == 0x8CE0u) {
        GLint curFbo = 0;
        ::glGetIntegerv(GL_FRAMEBUFFER_BINDING, &curFbo);
        if (CubeFboProxy* oldSlot = findCubeFboProxy(static_cast<GLuint>(curFbo))) {
            if (oldSlot->dirty) {
                flushCubeFboProxy(*oldSlot);
            }
            oldSlot->active = false;
            oldSlot->dirty = false;
            if (g_activeCubeProxy == oldSlot) {
                g_activeCubeProxy = nullptr;
            }
        }
    }
    ::glFramebufferTexture2D(target, attachment, textarget, texture, level);
}

void guestViewTracedGlUseProgram(GLuint program) {
    noteGlCallWithoutContext("glUseProgram",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.useProgram;
        if (g_glStats.useProgram <= 6) {
            guestViewWideLog("useProgram", program, g_glStats.useProgram);
        }
    }
    // The text probe follows the selected program so it can report every
    // draw the HUD's own 2D program makes.
    if (__builtin_expect(gfxTextProbeAnyEnabled(), 0)) {
        gfxTextProbeUseProgram(program);
    }
    if (!g_hostBinding) {
        g_liveGuestProgram = program;
    }
    ::glUseProgram(program);
}

void guestViewTracedGlViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    noteGlCallWithoutContext("glViewport",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.viewports;
        const bool changed =
            (g_glStats.lastViewport[2] != static_cast<uint32_t>(width) ||
             g_glStats.lastViewport[3] != static_cast<uint32_t>(height));
        g_glStats.lastViewport[0] = static_cast<uint32_t>(x);
        g_glStats.lastViewport[1] = static_cast<uint32_t>(y);
        g_glStats.lastViewport[2] = static_cast<uint32_t>(width);
        g_glStats.lastViewport[3] = static_cast<uint32_t>(height);
        if (changed) {
            ++g_glStats.viewportChanges;
        }
        // The viewport the guest uses, and WHICH framebuffer it is aimed at.
        //
        // MEASURED 2026-11-01 (q76/q77): the guest's viewport came out
        // 1280x720 while its layout was 2048x1152 (the port told it so in
        // onViewChangedJNI, and the guest printed "Res base: 2048x1152" and
        // scissored in 2048x1152 coordinates).  A viewport smaller than the
        // layout is the "the picture lands in a corner" symptom, so the
        // viewport has to be measured against the framebuffer it is aimed at
        // -- which is what this line says.
        if (rr3::gfxPerCallLog() && g_glStats.viewportChanges <= 200) {
            char diag[192];
            __builtin_snprintf(diag, sizeof(diag),
                "glViewport x=%d y=%d w=%d h=%d (change #%u, fbo=%u)",
                x, y, width, height, g_glStats.viewportChanges,
                g_glStats.lastBoundFramebuffer);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "viewport", 249, 0, diag);
        }
    }
    // THE VIEWPORT MUST MATCH THE FRAMEBUFFER IT DRAWS INTO.
    //
    // MEASURED 2026-11-01 (q77/q78): the guest lays its 2D UI out in a
    // 2048x1152 space -- its scissor rectangles are in 2048x1152
    // coordinates -- and then draws it through a 1280x720 viewport, which
    // is the size of the WINDOW.  The UI therefore lands outside the
    // viewport and the screen shows nothing but the background: the HD view
    // came out as a flat sky blue, every frame.
    //
    // The guest cannot know the right number, because the framebuffer it is
    // drawing into is the PORT's offscreen target -- the guest thinks it is
    // drawing into the 1280x720 window.  So when the framebuffer bound at
    // this moment IS the port's target, the viewport is the target's size.
    //
    // Only that one framebuffer is touched.  The guest's own framebuffers
    // are the guest's business: it sizes them itself and it has been
    // getting that right (its scene target is 2048x1152, measured).
    GLint useWidth = width;
    GLint useHeight = height;
    if (!g_hostBinding) {
        const uint32_t offscreen = guestViewOffscreenTargetFbo();
        if (offscreen != 0 &&
            g_glStats.lastBoundFramebuffer == static_cast<GLuint>(offscreen)) {
            uint32_t targetWidth = 0;
            uint32_t targetHeight = 0;
            guestViewOffscreenTargetSize(&targetWidth, &targetHeight);
            if (targetWidth != 0 && targetHeight != 0 &&
                (useWidth != static_cast<GLint>(targetWidth) ||
                 useHeight != static_cast<GLint>(targetHeight))) {
                useWidth = static_cast<GLint>(targetWidth);
                useHeight = static_cast<GLint>(targetHeight);
            }
        }
    }
    if (!g_hostBinding && width > 0 && height > 0) {
        // If RR3 shrinks the viewport on our live full-screen 3D scene FBO (e.g. a quarter-res
        // sub-pass at (0,0,W/4,H/4)) after full-screen 3D draws, snapshot full-screen depth
        // BEFORE that sub-viewport pass can overwrite the bottom-left corner!
        if (g_captureSceneDepth && g_sceneCaptureArmed &&
            g_lastActiveDrawFbo == g_sceneCaptureFbo &&
            !g_sceneFinalBlitted &&
            (g_sceneCarDraws + g_sceneWorldDraws + g_sceneGeneric3dDraws) >= 10u &&
            (x > 0 || y > 0 || width < g_sceneCaptureW || height < g_sceneCaptureH)) {
            g_sceneFinalBlitted = blitSceneDepthFromFbo(
                g_sceneCaptureFbo, g_liveDepthFbo, g_liveDepthTex,
                g_liveDepthW, g_liveDepthH, g_sceneCaptureW, g_sceneCaptureH,
                "scene-depth-blit", g_loggedSceneDepthBlit);
        }
        g_liveViewportW = static_cast<uint32_t>(width);
        g_liveViewportH = static_cast<uint32_t>(height);
    }
    ::glViewport(x, y, useWidth, useHeight);
}

void guestViewTracedGlScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    noteGlCallWithoutContext("glScissor",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.scissors;
        // The rectangle itself, not just the count. gui14 measured the whole
        // back buffer twice -- EARLY frame 30 and LATE frame 3000 -- and got
        // lit=0 of 921600 both times, with every one of the 921,600 red
        // channels in the lowest bin. The guest reports sc=1 for the entire
        // session against a full-screen lastViewport=0,0,1280,720, so a single
        // scissor box that is never resized is the cheapest explanation left:
        // enable GL_SCISSOR_TEST, discard every fragment outside it, and the
        // buffer stays exactly as glClear left it.
        //
        // This is the measurement that settles it either way. A box that covers
        // the screen refutes scissor; a box that does not confirms it.
        g_glStats.lastScissor[0] = static_cast<uint32_t>(x);
        g_glStats.lastScissor[1] = static_cast<uint32_t>(y);
        g_glStats.lastScissor[2] = static_cast<uint32_t>(width);
        g_glStats.lastScissor[3] = static_cast<uint32_t>(height);
        if (rr3::gfxPerCallLog()) {
            char diag[192];
            __builtin_snprintf(diag, sizeof(diag),
                "glScissor x=%d y=%d w=%d h=%d (call #%u, viewport=%u,%u,%u,%u)",
                x, y, width, height, g_glStats.scissors,
                g_glStats.lastViewport[0], g_glStats.lastViewport[1],
                g_glStats.lastViewport[2], g_glStats.lastViewport[3]);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "scissor", 249, 0, diag);
        }
    }
    // Snapshot full-screen 3D scene depth BEFORE any sub-rectangle glScissor
    // shrink (e.g. RR3's 1/4-res bottom-left (0,0,W/4,H/4) pass) overwrites it.
    if (!g_hostBinding && g_captureSceneDepth && g_sceneCaptureArmed &&
        g_lastActiveDrawFbo == g_sceneCaptureFbo &&
        !g_sceneFinalBlitted &&
        (g_sceneCarDraws + g_sceneWorldDraws + g_sceneGeneric3dDraws) >= 10u &&
        width > 0 && height > 0 &&
        (x > 0 || y > 0 || width < g_sceneCaptureW || height < g_sceneCaptureH)) {
        g_sceneFinalBlitted = blitSceneDepthFromFbo(
            g_sceneCaptureFbo, g_liveDepthFbo, g_liveDepthTex,
            g_liveDepthW, g_liveDepthH, g_sceneCaptureW, g_sceneCaptureH,
            "scene-depth-blit", g_loggedSceneDepthBlit);
    }
    ::glScissor(x, y, width, height);
}

GLenum guestViewTracedGlCheckFramebufferStatus(GLenum target) {
    noteGlCallWithoutContext("glCheckFramebufferStatus",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    const GLenum status = ::glCheckFramebufferStatus(target);
    if (g_glStatsEnabled) {
        ++g_glStats.fboChecks;
        g_glStats.lastFboStatus = status;
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            ++g_glStats.fboIncomplete;
            char details[192];
            std::snprintf(details, sizeof(details),
                          "target=0x%x fbo=%u status=0x%x size=%ux%u",
                          static_cast<unsigned>(target),
                          g_glStats.lastBoundFramebuffer,
                          static_cast<unsigned>(status),
                          g_glStats.lastNonZeroFboWidth,
                          g_glStats.lastNonZeroFboHeight);
            reportGlFailure("gl-fbo-incomplete", g_glStats.lastBoundFramebuffer,
                            status, details);
        }
    }
    return status;
}

void guestViewTracedGlBindBuffer(GLenum target, GLuint buffer) {
    noteGlCallWithoutContext("glBindBuffer",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.bindBuffer;
        g_glStats.lastBoundBuffer = buffer;
        if (buffer == 0) {
            ++g_glStats.bindBufferZero;
        }
    }
    ::glBindBuffer(target, buffer);
}

void guestViewTracedGlBindTexture(GLenum target, GLuint texture) {
    noteGlCallWithoutContext("glBindTexture",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.bindTexture;
        g_glStats.lastBoundTexture = texture;
        if (texture == 0) {
            ++g_glStats.bindTextureZero;
            // Preserve standard GLES semantics when the guest unbinds a texture
            // unit (texture == 0). The old bringup hack substituted an opaque
            // magenta/black checkerboard here, which painted over opponent car
            // bodywork during composite livery / unused decal slot binds.
        }
        else if (g_glStats.bindTexture <= 8) {
            guestViewWideLog("bind-tex", texture, target);
        }
        const GLuint errTex =
            g_guestErrorTextureId.load(std::memory_order_relaxed);
        if (errTex != 0 && texture == errTex) {
            const uint32_t n =
                g_guestErrorTexBinds.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (n <= 16u || n == 64u || n == 256u || n == 1024u) {
                char detail[192];
                std::snprintf(detail, sizeof(detail),
                              "tex=%u binds=%u target=0x%x fbo=%u draws=%u/%u",
                              texture, n, static_cast<unsigned>(target),
                              g_glStats.lastBoundFramebuffer,
                              g_glStats.drawArrays, g_glStats.drawElements);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "error-tex-bind", n, texture, detail);
            }
        }
    }
    if (target == GL_TEXTURE_2D) {
        g_liveBound2DTex = texture;
    }
    ::glBindTexture(target, texture);
}

void guestViewTracedGlDeleteTextures(GLsizei n, const GLuint* textures) {
    noteGlCallWithoutContext("glDeleteTextures",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (n > 0 && textures != nullptr) {
        for (GLsizei i = 0; i < n; ++i) {
            const GLuint tex = textures[i];
            if (tex == 0) continue;
            if (tex == g_liveBound2DTex) {
                g_liveBound2DTex = 0;
            }
            guestForgetTextureSize(tex);
            for (size_t j = 0; j < g_cubeTexMetaCount; ++j) {
                if (g_cubeTexMeta[j].tex == tex) {
                    g_cubeTexMeta[j] = g_cubeTexMeta[g_cubeTexMetaCount - 1];
                    --g_cubeTexMetaCount;
                    break;
                }
            }
            for (size_t j = 0; j < g_cubeFboProxyCount; ++j) {
                if (g_cubeFboProxies[j].cubeTex == tex) {
                    if (g_activeCubeProxy == &g_cubeFboProxies[j]) {
                        g_activeCubeProxy = nullptr;
                    }
                    g_cubeFboProxies[j].active = false;
                    g_cubeFboProxies[j].dirty = false;
                    g_cubeFboProxies[j].cubeTex = 0;
                }
            }
        }
        liveDashHudOnDeleteTextures(n, textures);
    }
    ::glDeleteTextures(n, textures);
}

void guestViewTracedGlGenTextures(GLsizei n, GLuint* textures) {
    noteGlCallWithoutContext("glGenTextures",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    ::glGenTextures(n, textures);
    if (g_glStatsEnabled) {
        g_glStats.genTextures += static_cast<uint32_t>(n > 0 ? n : 0);
        if (n > 0 && textures != nullptr) {
            g_glStats.lastGenTexture = textures[0];
            if (g_glStats.genTextures <= 8 || rr3::gfxPerCallLog()) {
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "gen-textures",
                                    static_cast<unsigned long long>(g_glStats.genTextures),
                                    textures[0]);
            }
        }
    }
}

void guestViewTracedGlGenBuffers(GLsizei n, GLuint* buffers) {
    noteGlCallWithoutContext("glGenBuffers",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    ::glGenBuffers(n, buffers);
    if (g_glStatsEnabled) {
        g_glStats.genBuffers += static_cast<uint32_t>(n > 0 ? n : 0);
        if (n > 0 && buffers != nullptr) {
            g_glStats.lastGenBuffer = buffers[0];
            if (g_glStats.genBuffers <= 8) {
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "gen-buffers",
                                    static_cast<unsigned long long>(g_glStats.genBuffers),
                                    buffers[0]);
            }
        }
    }
}

void guestViewTracedGlVertexAttribPointer(GLuint index, GLint size, GLenum type,
                                          GLboolean normalized, GLsizei stride,
                                          const void* pointer) {
    noteGlCallWithoutContext("glVertexAttribPointer",
                              reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (g_glStatsEnabled) {
        ++g_glStats.vertexAttribPointer;
    }
    // The guest submits CLIENT-SIDE vertex arrays: this pointer is the
    // address of the guest's own memory, and it is the only place the
    // vertices of a quad can be read from. The text probe needs it.
    if (__builtin_expect(gfxTextProbeAnyEnabled(), 0)) {
        gfxTextProbeVertexAttribPointer(index, size, type, normalized, stride, pointer);
    }
    ::glVertexAttribPointer(index, size, type, normalized, stride, pointer);
}

// Read-only sample of the guest's path-resolver gate.
//
// ELF 0x12bf4dc, the resolver the guest runs on every asset name:
//   ldrb w8,[x0,#1] ; cmp w8,#':' ; b.ne 0x12bf548     -- volume prefix?
//   0x12bf548: adrp x8,#0x1f78000 ; ldr x8,[x8,#0xd30] ; ldrb w8,[x8]
//   0x12bf554: cbnz w8, 0x12bf5fc                    -- gate byte set -> ok
//   0x12bf698: ldrb w8,[x20] ; cmp w8,#'/' ; b.ne 0x12bf6d8
//   0x12bf6d8: mov w0, wzr                            -- returns 0, failure
//
// The gate byte is the FIRST BYTE of whatever *(0x1f78d30) designates, and it is
// not necessarily a string: sampled in the frame loop, that address held
// [01 00 00 00 00 00 00 00 | ptr | ptr | ptr] -- a leading flag followed by
// three heap pointers. Reading those bytes as a NUL-terminated string and
// reporting the result as "the content root is empty" is precisely the mistake
// this comment exists to prevent, so it prints the byte and the raw head, never
// a string built by guessing a layout.
void noteContentRootGate(const char* site, uintptr_t renderTarget) {
    static constexpr uint64_t kRenderExportElfVa = 0x12B3614ULL;
    static constexpr uint64_t kContentRootElfVa = 0x1F78D30ULL;
    if (renderTarget == 0) {
        return;
    }
    const uint64_t bias = static_cast<uint64_t>(renderTarget) - kRenderExportElfVa;
    const auto slot = static_cast<uintptr_t>(bias + kContentRootElfVa);
    const auto slotValue = *reinterpret_cast<const volatile uintptr_t*>(slot);
    unsigned long long head[2] = {0, 0};
    unsigned gateByte = 0xFFFFFFFFu;
    if (slotValue != 0) {
        const auto obj = static_cast<uintptr_t>(slotValue);
        head[0] = *reinterpret_cast<const volatile unsigned long long*>(obj);
        head[1] = *reinterpret_cast<const volatile unsigned long long*>(obj + 8);
        gateByte = *reinterpret_cast<const volatile unsigned char*>(obj);
    }
    char line[208];
    __builtin_snprintf(line, sizeof(line),
                      "contentroot-gate: site=%s slot=0x%llx value=0x%llx"
                      " gatebyte=0x%02x(%s) head0=%016llx head1=%016llx",
                      site, static_cast<unsigned long long>(slot),
                      static_cast<unsigned long long>(slotValue), gateByte,
                      gateByte == 0xFF ? "NOSLOT"
                                       : (gateByte == 0 ? "ZERO-resolver-returns-0"
                                                        : "SET-ok"),
                      head[0], head[1]);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "contentroot-gate", 300, gateByte, line);
}

void guestViewNoteAndroidLog(const char* text) {
    // THE TEARDOWN REPAIR'S ANCHOR MOVED HERE.
    //
    // It used to live in androidLogVPrint, on the argument that the guest's NDK
    // shim 0x109fa18 ends in `bl __android_log_vprint@plt`. That is true of ONE
    // of the three ways a guest log reaches this function, and an unconditional
    // entry trace in front of the repair proved it with no ambiguity: over a run
    // that produced 687 guest log lines, the repair was entered exactly THREE
    // times, with settled=0 and t_in_attempt=0 on all three -- so nothing was
    // being eaten by an early return. Those three anchors matched the first
    // three guest log lines and then nothing. The other 684 lines arrive via
    // jniCallVoidMethod / jniCallStaticVoidMethodV.
    //
    // Hooking here instead is total: this is the ONLY function that can emit
    // phase=guest-log-any, so every guest log passes through it no matter which
    // import the caller used.
    //
    // And the anchor is still safe. The disassembly of the built ELF shows this
    // function has NO frame record at entry (cbz x0, ... at 1ebe0; the
    // stp x29,x30 lands 0x1a8 bytes later, on a conditional path), which is
    // exactly why reading x29 HERE yields the CALLER's frame pointer rather than
    // a half-built local one. That was the reason it was rejected as an anchor
    // when androidLogVPrint was available; on its own it is the correct place,
    // and the walk already tolerates host frames between here and the guest.
    {
        uintptr_t anchorFp = 0;
        __asm__("mov %0, x29" : "=r"(anchorFp));
        guestTeardownRepairOnLog(anchorFp);
    }
    if (text == nullptr) {
        return;
    }
    // Item 3. The predicate below is a size-control heuristic, and it swallowed
    // exactly the evidence this port needed: every guest __android_log_print
    // line from the Cloudcell document subsystem was dropped before reaching
    // the log, so the guest's own account of its failure was discarded. Two
    // bounded changes:
    //   1. keep lines whose text carries the Cloudcell document tag (ctd.), and
    //   2. keep a fixed quota of lines whatever their content, so no filter can
    //      again hide an entire subsystem.
    // The existing per-line budget (the 120-byte hash window) is unchanged.
    // Note guestViewNoteAndroidLog receives the FORMAT string only; the tag
    // never reaches this predicate, so rule 1 depends on the guest naming
    // ctd.dat in its message text. Rule 2 is the backstop for when it does not.
    bool interesting = false;
    bool cloudcell = false;
    for (const char* p = text; *p != '\0'; ++p) {
        if ((p[0] == 'V' && p[1] == 'I' && p[2] == 'E' && p[3] == 'W') ||
            (p[0] == 's' && p[1] == 'p' && p[2] == 'l' && p[3] == 'a') ||
            (p[0] == 'h' && p[1] == 'i' && p[2] == 'd' && p[3] == 'e') ||
            (p[0] == 'o' && p[1] == 'r' && p[2] == 'i' && p[3] == 'e')) {
            interesting = true;
            break;
        }
        if (p[0] == 'c' && p[1] == 't' && p[2] == 'd' && p[3] == '.') {
            cloudcell = true;
            break;
        }
    }
    if (interesting || cloudcell) {
        uint32_t hash = 2166136261u;
        for (const char* p = text; *p != '\0' && p < text + 120; ++p) {
            hash ^= static_cast<uint8_t>(*p);
            hash *= 16777619u;
        }
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "guest-log", 76, hash, text);
        return;
    }
    // Always capture a bounded stream of guest texture/shader/streaming error
    // lines even when percall=0 so texture fallback causes stay diagnosable.
    {
        const bool texErr =
            std::strstr(text, "Failed to load") != nullptr ||
            std::strstr(text, "Decompression error") != nullptr ||
            std::strstr(text, "FileStreaming") != nullptr ||
            std::strstr(text, "Not enough data") != nullptr ||
            std::strstr(text, "Compressed format") != nullptr ||
            std::strstr(text, "CarLivery") != nullptr ||
            std::strstr(text, "mtTextureManager") != nullptr ||
            std::strstr(text, "mtTextureBin") != nullptr ||
            std::strstr(text, "mtResourceCache") != nullptr ||
            std::strstr(text, "unable to load file") != nullptr ||
            std::strstr(text, "Mipmapped texture") != nullptr ||
            std::strstr(text, "Failed memory-mapping") != nullptr ||
            std::strstr(text, "Failed creating") != nullptr ||
            std::strstr(text, "Failed opening") != nullptr ||
            std::strstr(text, "No livery data") != nullptr ||
            std::strstr(text, "Unable to find livery") != nullptr ||
            std::strstr(text, "compile error") != nullptr ||
            std::strstr(text, "link error") != nullptr;
        if (texErr) {
            static std::atomic<uint32_t> s_texErrCount{0};
            const uint32_t idx =
                s_texErrCount.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (idx <= 64u) {
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                    "guest-tex-err", idx, 0, text);
            }
            if (!rr3::gfxPerCallLog()) {
                return;
            }
        }
    }
    if (!rr3::gfxPerCallLog()) {
        return;
    }
    uint32_t hash = 2166136261u;
    for (const char* p = text; *p != '\0' && p < text + 120; ++p) {
        hash ^= static_cast<uint8_t>(*p);
        hash *= 16777619u;
    }
    // Content-independent quota. The guest boot is deterministic, so this count
    // is reproducible run to run; 200 bounds the growth of the archived run's
    // 570-line log by ~35% from a stream whose volume is not yet measured, and
    // it only ever ADDS lines that were previously dropped, so the VIEW / splash
    // evidence above keeps its existing share. Once the cap is hit, the filter
    // says so in at most 4 more lines, so a dropped line is never mistaken for
    // a guest that printed nothing.
    static unsigned s_quota = 0;
    static unsigned s_dropReports = 0;
    if (s_quota < kAndroidLogAnyBudget) {
        ++s_quota;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "guest-log-any", s_quota, hash, text);
    }
    else if (s_dropReports < 4) {
        ++s_dropReports;
        char details[96];
        std::snprintf(details, sizeof(details),
                      "dropped_by_content_filter reports=%u cap=%u reason=quota_spent",
                      s_dropReports, kAndroidLogAnyBudget);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "guest-log-drop", s_dropReports, 0, details);
    }
}

void guestViewWideLog(const char* phase, unsigned long long a,
                      unsigned long long b, const char* details) {
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        phase, a, b, details);
}

} // namespace rr3
