#include "rr3/recovery_guard.hpp"
#include "rr3/libcxx_shims.hpp"
#include "rr3/elf_preflight.hpp"

#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <switch.h>

extern "C" {
alignas(16) unsigned char __nx_exception_stack[0x10000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
void __libnx_exception_handler(ThreadExceptionDump* dump);
}

namespace {
bool g_crashFileOpen = false;
bool g_crashRecorded = false;
char g_crashFilePath[128]{};
unsigned int g_handlingCrash = 0;
char g_crashText[2048]{};
size_t g_crashLength = 0;
// Handle of the thread that is currently inside the exception handler, so the
// second one in can name the first instead of both claiming the same registers.
unsigned int g_crashFaultingThread = 0;

// Serialises every writer of the shared g_crashFile / g_crashFileOpen /
// g_crashLength trio: guestTracedAbort, guestTracedExit and guestTracedRaise
// can all be entered by two guest threads at once, and they interleave into one
// FsFile. This is a libnx Mutex, the same primitive pthread_bridge.cpp's
// gRegistryLock already takes on guest paths, and deliberately NOT a std::mutex:
// an earlier attempt to put a std::mutex on a guest-visible path here starved
// the emulator's scheduler and burned 187 s of CPU.
Mutex g_crashFileMutex{};

// ---------------------------------------------------------------------------
// Cached append handles for appendGuestBootLine().
//
// Measured: the archived run 20261003-170207-percall-io recorded 911 filesystem
// HLE round-trips (565 on guest-view.log, 282 on guest-boot.progress), and the
// count was byte-identical across three consecutive runs because it is a pure
// function of the deterministic guest start-up sequence. The per-line
// fopen("a") is what produces one of those round-trips per line, and 120+ call
// sites put it on GL entry points (per draw call), per JNI call and per symbol
// resolution.
//
// Fixed-size table, no dynamic container: this file stays allocation-light and
// -fno-exceptions clean. Append mode ONLY -- see writeGuestBootProgressImpl for
// why a truncate-mode handle can never live here.
// ---------------------------------------------------------------------------
constexpr size_t kGuestLogCacheSlots = 8;
constexpr size_t kGuestLogPathMax = 192;

struct GuestLogCacheSlot {
    char path[kGuestLogPathMax];
    std::FILE* file;
    bool used;
};

GuestLogCacheSlot g_logCache[kGuestLogCacheSlots];
unsigned int g_logCacheVictim = 0;
unsigned long long g_logCacheOpens = 0;
unsigned long long g_logCacheReuses = 0;
unsigned long long g_logCacheReopens = 0;
// HOW MANY LINES ARE WAITING FOR THE BULK FLUSH.
//
// MEASURED 2026-11-10: the per-line flush was 42 card writes a frame, and
// the card write's wait was the guest's CPU lifeline (see appendGuestBootLine).
// 64 lines is about one and a half frames of the busiest log, so the card
// sees about one write per frame and a half instead of forty-two.
constexpr unsigned long long kGuestLogFlushLines = 64ULL;
unsigned long long g_logPendingLines = 0;
unsigned int g_logCacheAnnounced = 0;

// One lock for the whole cache, not one per slot: the critical section is a
// single fprintf + fflush with no allocation, so per-slot locking would only
// add a lock-ordering question. See the thread-safety block in
// appendGuestBootLine for why this is a libnx Mutex and not something cheaper.
Mutex g_logCacheMutex{};

// Caller holds g_logCacheMutex. Finds the slot for `path`, or claims a free one,
// or evicts the round-robin victim. An eviction fclose is lossless: the handle
// is "a", so a later reopen continues at EOF.
GuestLogCacheSlot* logCacheSlotLocked(const char* path) {
    for (size_t index = 0; index < kGuestLogCacheSlots; ++index) {
        GuestLogCacheSlot& slot = g_logCache[index];
        if (slot.used && std::strcmp(slot.path, path) == 0) {
            return &slot;
        }
    }
    size_t chosen = kGuestLogCacheSlots;
    for (size_t index = 0; index < kGuestLogCacheSlots; ++index) {
        if (!g_logCache[index].used) {
            chosen = index;
            break;
        }
    }
    if (chosen == kGuestLogCacheSlots) {
        chosen = g_logCacheVictim;
        g_logCacheVictim = static_cast<unsigned int>((chosen + 1) % kGuestLogCacheSlots);
        GuestLogCacheSlot& victim = g_logCache[chosen];
        if (victim.file != nullptr) {
            std::fclose(victim.file);
        }
        victim.used = false;
    }
    GuestLogCacheSlot& slot = g_logCache[chosen];
    std::strncpy(slot.path, path, kGuestLogPathMax - 1);
    slot.path[kGuestLogPathMax - 1] = '\0';
    slot.file = nullptr;
    slot.used = true;
    return &slot;
}

void crashText(const char* text) {
    while (*text != '\0' && g_crashLength < sizeof(g_crashText)) {
        g_crashText[g_crashLength++] = *text++;
    }
}

void crashHex(const char* name, u64 value) {
    crashText(name);
    crashText("=");
    constexpr char digits[] = "0123456789abcdef";
    for (int shift = 60; shift >= 0; shift -= 4) {
        if (g_crashLength < sizeof(g_crashText)) {
            g_crashText[g_crashLength++] = digits[(value >> shift) & 15];
        }
    }
    crashText("\n");
}
}

extern "C" void __libnx_exception_handler(ThreadExceptionDump* dump) {
    // __nx_exceptiondump is a PROCESS-GLOBAL object (libnx's weak BSS symbol,
    // which this file does not override). If two guest threads fault, the
    // second one overwrites pc/lr/cpu_gprs[] before this handler has read them,
    // so the register block below can describe a different thread than the one
    // that died. The registers are what they are; what this adds is the
    // faulting thread's own identity next to them -- u64 tpidr and the kernel
    // Handle are read on the faulting thread's own stack, so they always belong
    // to the thread that actually faulted -- plus an explicit verdict.
    //
    // Honest limit: g_handlingCrash can only see a SECOND HANDLER that is
    // already running. A thread that faulted, overwrote the global dump, and
    // was killed by the kernel before ever entering here is invisible to this
    // guard, so the normal-path verdict below is "best-effort", not
    // "verified". Nothing in here proves the registers are this thread's.
    const unsigned int concurrentFault =
        __atomic_exchange_n(&g_handlingCrash, 1U, __ATOMIC_RELAXED);
    u64 tpidr = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tpidr));
    const unsigned int curThread = threadGetCurHandle();
    if (concurrentFault != 0) {
        // Still never returns (svcExitProcess below), but write the short
        // record first: a double fault is otherwise completely invisible, and
        // it is the one case where the register block is known to be wrong.
        // Check concurrentFault BEFORE updating g_crashFaultingThread so
        // first_fault_thread reports the first faulting thread, and format into
        // a stack-local buffer so we never race on global g_crashText.
        char localText[512]{};
        size_t localLen = 0;
        const auto appendLocal = [&](const char* text) {
            while (*text != '\0' && localLen < sizeof(localText)) {
                localText[localLen++] = *text++;
            }
        };
        const auto appendLocalHex = [&](const char* name, u64 value) {
            appendLocal(name);
            appendLocal("=");
            constexpr char digits[] = "0123456789abcdef";
            for (int shift = 60; shift >= 0; shift -= 4) {
                if (localLen < sizeof(localText)) {
                    localText[localLen++] = digits[(value >> shift) & 15];
                }
            }
            appendLocal("\n");
        };
        appendLocal("RR3 exception-v1\nstatus=concurrent-fault\n");
        appendLocalHex("fault_thread", curThread);
        appendLocalHex("fault_tpidr_el0", tpidr);
        appendLocalHex("first_fault_thread",
                       __atomic_load_n(&g_crashFaultingThread, __ATOMIC_ACQUIRE));
        appendLocal("thread_attribution=unverified\n");
        svcOutputDebugString(localText, localLen);
        // TryLock, never Lock: this runs on a kernel exception stack, and the
        // thread holding the lock may itself be the one that is faulting. If the
        // lock is busy the other writer is already recording a termination and
        // the process is going down regardless; parking here would be worse.
        if (g_crashFileOpen && g_crashFilePath[0] != '\0' && mutexTryLock(&g_crashFileMutex)) {
            FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
            if (sd != nullptr) {
                (void)fsFsDeleteFile(sd, g_crashFilePath);
                if (R_SUCCEEDED(fsFsCreateFile(sd, g_crashFilePath, 0, 0))) {
                    FsFile crashFile{};
                    if (R_SUCCEEDED(fsFsOpenFile(sd, g_crashFilePath,
                                                 FsOpenMode_Write | FsOpenMode_Append,
                                                 &crashFile))) {
                        fsFileWrite(&crashFile, 0, localText, localLen,
                                    FsWriteOption_Flush);
                        fsFileClose(&crashFile);
                    }
                }
            }
            mutexUnlock(&g_crashFileMutex);
        }
        svcExitProcess();
    }
    __atomic_store_n(&g_crashFaultingThread, curThread, __ATOMIC_RELEASE);
    g_crashLength = 0;
    crashText("RR3 exception-v1\nstatus=exception\n");
    crashHex("handler", reinterpret_cast<uintptr_t>(&__libnx_exception_handler));
    crashHex("error_desc", dump->error_desc);
    crashHex("fault_thread", threadGetCurHandle());
    crashHex("fault_tpidr_el0", tpidr);
    crashHex("pc", dump->pc.x);
    crashHex("lr", dump->lr.x);
    crashHex("sp", dump->sp.x);
    crashHex("fp", dump->fp.x);
    crashHex("far", dump->far.x);
    crashHex("esr", dump->esr);
    // THE EXCEPTION CLASS, DECODED FROM THE ESR.
    //
    // The ARMv8-A exception encoding puts the class in ESR[31:26]:
    //
    //   0x24 = "Data Abort from a lower Exception level" (the AArch64
    //          form).  Its ISS carries a 64-bit data-abort status in
    //          ISS[5:0]: ISS = 0x05 gives DFSC = 0b000101 = "Translation
    //          fault, level 1", and WnR = ISS[6] = 0 means the faulting
    //          access was a READ.
    //   0x0C = "Failed pointer authentication check" (SPAL), whose ESR is
    //          0x3000_00xx -- a different value from ours.
    //
    // MEASURED 2026-11-10 (the console): the ESR was 0x92000005, so EC =
    // 0x24 and the fault was a stage-1 translation fault on a read -- an
    // ordinary unmapped access.  A later reading of the same number called
    // 0x24 "SPAL", and that wrong reading sent a whole investigation after
    // TPIDR_EL0 and PAC keys instead of after the unmapped address.  The
    // fault_class line below decodes the ESR every time, so this cannot be
    // misread again.
    //
    // crashHex() and not the C++ formatting helpers: this handler runs on
    // the kernel's exception stack, where nothing may allocate and nothing
    // may call into the C++ runtime.  The contract test
    // (tests/test_graphics_isolation_contract.py) enforces that.
    crashHex("ec", (dump->esr >> 26) & 0x3fULL);
    {
        const u64 ec = (dump->esr >> 26) & 0x3fULL;
        const u64 dfsc = dump->esr & 0x3fULL;
        const char* faultClass = "unknown";
        if (ec == 0x0cULL) {
            faultClass = "spal";
        } else if (ec == 0x24ULL || ec == 0x25ULL) {
            // 0x24 is the AArch64 "Data Abort from a lower Exception level"
            // and 0x25 the same form from the SAME level; both carry the
            // 64-bit data-abort status in ISS[5:0].
            faultClass = (dfsc == 0x05ULL) ? "data-abort-translation-fault-l1"
                                           : "data-abort";
        } else if (ec == 0x13ULL || ec == 0x16ULL || ec == 0x17ULL || ec == 0x18ULL) {
            // The instruction aborts: 0x13 lower EL, 0x16 the 64-bit EL
            // form, 0x17 the same level, 0x18 the 64-bit form of that.
            faultClass = "instruction-abort";
        } else if (ec == 0x20ULL || ec == 0x21ULL) {
            // 0x20 and 0x21 are DATA aborts from a lower and from the same
            // Exception level (the AArch32 forms).  The 64-bit forms of the
            // data aborts are 0x24 and 0x25, above.
            faultClass = "data-abort";
        }
        crashText("fault_class=");
        crashText(faultClass);
        crashText("\n");
    }
    // WHOSE CODE FAULTED.
    //
    // The one question the console crash has not answered is whether the
    // faulting pc is the port's code or the guest's, and everything else
    // follows from the answer: the port's fix is a port fix, and the
    // guest's fix is about the context the guest runs in.  One line each,
    // written before the process goes down.
    {
        char where[128];
        if (rr3::loaderLocateAddress(dump->pc.x, where, sizeof(where))) {
            crashText("pc_attribution=");
            crashText(where);
            crashText("\n");
        }
        if (rr3::loaderLocateAddress(dump->lr.x, where, sizeof(where))) {
            crashText("lr_attribution=");
            crashText(where);
            crashText("\n");
        }
        // WHOSE MEMORY FAULTED.  The pc says whose CODE ran; the far says
        // whose DATA was touched, which is the other half of the question
        // and the one the 2026-11-10 crash needed answered.
        if (rr3::loaderLocateAddress(dump->far.x, where, sizeof(where))) {
            crashText("far_attribution=");
            crashText(where);
            crashText("\n");
        }
    }
    // WAS THE GUEST IMAGE MAPPED WHEN IT FAULTED?
    //
    // A 0 here IS the 2026-11-10 crash in one field: the port published the
    // guest's load bias before it mapped the image, so a reader trusted a
    // bias whose bytes did not exist yet and faulted on them.
    crashHex("main_image_mapped", rr3::loaderMainImageMapped() ? 1ULL : 0ULL);
    crashHex("pstate", dump->pstate);
    for (unsigned int index = 0; index < 29; ++index) {
        char name[] = {'x', static_cast<char>('0' + index / 10),
                       static_cast<char>('0' + index % 10), '\0'};
        crashHex(name, dump->cpu_gprs[index].x);
    }
    crashText("thread_attribution=best-effort-global-dump\n");
    svcOutputDebugString(g_crashText, g_crashLength);
    if (g_crashFileOpen && mutexTryLock(&g_crashFileMutex)) {
        g_crashRecorded = true;
        FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
        if (sd != nullptr && g_crashFilePath[0] != '\0') {
            FsFile out{};
            (void)fsFsDeleteFile(sd, g_crashFilePath);
            if (R_SUCCEEDED(fsFsCreateFile(sd, g_crashFilePath, 0, 0)) &&
                R_SUCCEEDED(fsFsOpenFile(sd, g_crashFilePath,
                                         FsOpenMode_Write | FsOpenMode_Append, &out))) {
                fsFileWrite(&out, 0, g_crashText, g_crashLength, FsWriteOption_Flush);
                fsFileClose(&out);
            }
        }
        mutexUnlock(&g_crashFileMutex);
    }
    else if (!g_crashFileOpen) {
        // The capture file is only armed for the guest view branch, so a fault
        // earlier in boot used to end in svcExitProcess with no record at all:
        // this handler swallows the exception, so Atmosphere writes no report
        // for the NRO either (2026-11-03 console run: log ended inside
        // dryLoadElfFile, and the only crash reports were hbl's). Write a
        // fixed-name file directly. No allocation; the process is going down.
        FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
        constexpr char kEarlyPath[] = "/switch/rr3-native-rehost.crash-early.txt";
        FsFile early{};
        if (sd != nullptr) {
            (void)fsFsDeleteFile(sd, kEarlyPath);
            if (R_SUCCEEDED(fsFsCreateFile(sd, kEarlyPath, 0, 0)) &&
                R_SUCCEEDED(fsFsOpenFile(sd, kEarlyPath,
                                         FsOpenMode_Write | FsOpenMode_Append, &early))) {
                fsFileWrite(&early, 0, g_crashText, g_crashLength, FsWriteOption_Flush);
                fsFileClose(&early);
            }
        }
    }
    svcExitProcess();
}

namespace rr3 {

static void purgeStaleArmedCrashFiles() {
    DIR* dir = ::opendir("sdmc:/switch");
    if (dir == nullptr) {
        return;
    }
    constexpr const char* kPrefix = "rr3-native-rehost.crash-";
    const size_t prefixLen = std::strlen(kPrefix);
    while (struct dirent* ent = ::readdir(dir)) {
        const char* name = ent->d_name;
        const size_t nameLen = std::strlen(name);
        if (nameLen <= prefixLen + 4 ||
            std::strncmp(name, kPrefix, prefixLen) != 0 ||
            std::strcmp(name + nameLen - 4, ".txt") != 0) {
            continue;
        }
        char full[256]{};
        std::snprintf(full, sizeof(full), "sdmc:/switch/%s", name);
        struct stat st{};
        if (::stat(full, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 64) {
            continue;
        }
        std::FILE* fp = std::fopen(full, "rb");
        if (fp == nullptr) {
            continue;
        }
        char buf[72]{};
        const size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
        std::fclose(fp);
        buf[n] = '\0';
        // Only remove empty pre-armed markers left behind by normal Switch HOME->X exits.
        // Never remove any genuine exception or termination report.
        if (std::strstr(buf, "status=armed") != nullptr &&
            std::strstr(buf, "status=exception") == nullptr &&
            std::strstr(buf, "status=termination-request") == nullptr &&
            std::strstr(buf, "pc_attribution=") == nullptr) {
            (void)std::remove(full);
        }
    }
    ::closedir(dir);
}

bool prepareGuestCrashCapture() {
    if (g_crashFileOpen) {
        return false;
    }
    purgeStaleArmedCrashFiles();
    FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
    if (sd == nullptr) {
        return false;
    }
    char path[128]{};
    std::snprintf(path, sizeof(path), "/switch/rr3-native-rehost.crash-%016llx.txt",
                  static_cast<unsigned long long>(armGetSystemTick()));
    // Lazy-create crash file ONLY on an actual exception or termination request so
    // normal Switch HOME->X exits NEVER leave behind misleading empty crash-*.txt files.
    androidSetAbortMessage(nullptr);
    g_crashFileOpen = true;
    g_crashRecorded = false;
    std::snprintf(g_crashFilePath, sizeof(g_crashFilePath), "%s", path);
    return true;
}

void finishGuestCrashCapture() {
    // Guest workers routinely outlive the probe (see guestPthreadQuiesceAll),
    // so this can run while a guest thread is still inside
    // recordGuestTermination. Same mutex, same reason.
    mutexLock(&g_crashFileMutex);
    if (g_crashFileOpen) {
        g_crashFileOpen = false;
        if (!g_crashRecorded && g_crashFilePath[0] != '\0') {
            FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
            if (sd != nullptr) {
                (void)fsFsDeleteFile(sd, g_crashFilePath);
            }
        }
        g_crashFilePath[0] = '\0';
    }
    mutexUnlock(&g_crashFileMutex);
}

[[noreturn]] void guestTracedAbort() {
    recordGuestTermination("abort", 0, reinterpret_cast<unsigned long long>(__builtin_return_address(0)));
    std::abort();
}

[[noreturn]] void guestTracedExit(int status) {
    recordGuestTermination("exit", static_cast<unsigned long long>(status), reinterpret_cast<unsigned long long>(__builtin_return_address(0)));
    std::exit(status);
}

int guestTracedRaise(int signal) {
    recordGuestTermination("raise", static_cast<unsigned long long>(signal), reinterpret_cast<unsigned long long>(__builtin_return_address(0)));
    return std::raise(signal);
}
void recordGuestTermination(const char* kind, unsigned long long value,
                            unsigned long long caller) {
    // Two guest threads reaching abort/raise at the same time both used to read
    // g_crashFileOpen, then write the same g_crashFile handle concurrently and
    // shred each other's record. Serialised on the libnx Mutex above; held
    // across the whole body, including the file write, because the interleaving
    // that matters is two fsFileWrite calls sharing one cursor.
    mutexLock(&g_crashFileMutex);
    if (!g_crashFileOpen) {
        mutexUnlock(&g_crashFileMutex);
        return;
    }
    g_crashRecorded = true;
    char text[2048]{};
    size_t size = 0;
    const auto append = [&](const char* input) {
        while (*input != '\0' && size < sizeof(text)) text[size++] = *input++;
    };
    const auto hex = [&](const char* name, unsigned long long number) {
        append(name);
        constexpr char digits[] = "0123456789abcdef";
        for (int shift = 60; shift >= 0; shift -= 4) {
            if (size < sizeof(text)) text[size++] = digits[(number >> shift) & 15];
        }
        append("\n");
    };
    append("RR3 termination-v2\nstatus=termination-request\nkind=");
    append(kind != nullptr ? kind : "unknown");
    append("\n");
    hex("caller=", caller);
    hex("value=", value);
    append("abort_message_begin\n");
    append(guestAbortMessage());
    append("\nabort_message_end\n");
    svcOutputDebugString(text, size);
    while (size < sizeof(text)) text[size++] = ' ';
    text[sizeof(text) - 1] = '\n';
    FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
    if (sd != nullptr && g_crashFilePath[0] != '\0') {
        FsFile out{};
        (void)fsFsDeleteFile(sd, g_crashFilePath);
        if (R_SUCCEEDED(fsFsCreateFile(sd, g_crashFilePath, 0, 0)) &&
            R_SUCCEEDED(fsFsOpenFile(sd, g_crashFilePath,
                                     FsOpenMode_Write | FsOpenMode_Append, &out))) {
            fsFileWrite(&out, 0, text, size, FsWriteOption_Flush);
            fsFileClose(&out);
        }
    }
    mutexUnlock(&g_crashFileMutex);
}


bool recoveryMarkerExists(const char* path) {
    if (path == nullptr) {
        return false;
    }
    std::FILE* file = std::fopen(path, "r");
    if (file == nullptr) {
        return false;
    }
    std::fclose(file);
    return true;
}

bool beginGuardedAction(const char* path, const char* action) {
    return beginGuardedActionSnapshot(path, action, nullptr);
}

bool beginGuardedActionSnapshot(const char* path, const char* action,
                                const char* snapshot) {
    if (path == nullptr) {
        return false;
    }
    std::FILE* file = std::fopen(path, "w");
    if (file == nullptr) {
        return false;
    }
    std::fprintf(file, "pending=%s\n",
                 action != nullptr && action[0] != '\0' ? action : "unknown");
    if (snapshot != nullptr && snapshot[0] != '\0') {
        std::fprintf(file, "%s\n", snapshot);
    }
    std::fprintf(file, "clear_only_after_success=1\n");
    const bool flushed = std::fflush(file) == 0;
    const bool synced = flushed && fsync(fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    return synced && closed;
}

bool completeGuardedAction(const char* path) {
    if (path == nullptr) {
        return false;
    }
    if (!recoveryMarkerExists(path)) {
        return true;
    }
    return std::remove(path) == 0;
}

// Shared body of the two progress writers. `syncCard` is the only difference
// between them; see the rationale above appendGuestBootLine for why the
// blocked-wait breadcrumb must not pay for a whole-card sync.
//
// This writer is deliberately NOT cached, and its per-call fopen("w") stays.
// The truncate is the contract, not an accident: the header declares this file
// as the "last-reached phase/ordinal" breadcrumb, and readGuestBootProgress
// returns the file from its FIRST byte, so accumulating every write would make
// the reader show the first phase ever written instead of the current one, and
// would destroy exactly the recovery evidence the truncate exists to preserve.
// Only append-mode handles can be cached and reused without loss; a cached "a"
// handle that is closed and reopened still continues at EOF.
//
// So the 282 guest-boot.progress round-trips in the archived run stay. That is
// the honest accounting: 565 of the 911 are removable here, 282 are not.
static bool writeGuestBootProgressImpl(const char* path, const char* phase,
                                       unsigned long long ordinal,
                                       unsigned long long target,
                                       const char* details, bool syncCard) {
    if (path == nullptr) {
        return false;
    }
    std::FILE* file = std::fopen(path, "w");
    if (file == nullptr) {
        return false;
    }
    std::fprintf(file, "phase=%s ordinal=%llu target=%016llx%s%s\n",
                 phase != nullptr && phase[0] != '\0' ? phase : "unknown",
                 ordinal, target, details != nullptr ? " " : "",
                 details != nullptr ? details : "");
    const bool flushed = std::fflush(file) == 0;
    // Short-circuited exactly as before: fsync still runs only after a
    // successful flush, and never at all when syncCard is false.
    const bool durable = !syncCard || fsync(fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    return flushed && durable && closed;
}

bool writeGuestBootProgress(const char* path, const char* phase,
                            unsigned long long ordinal,
                            unsigned long long target,
                            const char* details) {
    return writeGuestBootProgressImpl(path, phase, ordinal, target, details,
                                      true);
}

// Byte-for-byte the same line in the same file, without the whole-card fsync.
// The stage-9 phase checkpoints stay durable; the blocked-wait breadcrumb uses
// this one, because it is the only progress write that can fire twice a second
// per blocked guest thread and therefore the only one that was turning a
// diagnostic into an emulated-SDMC stall. fclose() still flushes to the
// filesystem, so a device run still shows the last blocked primitive; what is
// lost is only durability across a power cut, which a "this thread is stuck"
// breadcrumb does not need.
bool writeGuestBootProgressNoSync(const char* path, const char* phase,
                                 unsigned long long ordinal,
                                 unsigned long long target,
                                 const char* details) {
    return writeGuestBootProgressImpl(path, phase, ordinal, target, details,
                                      false);
}

// The running guest log. Deliberately NOT fsync'd.
//
// fsync() on an emulated SDMC card is a whole-card sync, and this function is
// on the hot path: the census emits ~250 lines per 4 s sweep, i.e. roughly 60
// full card syncs per second, all on the same device the guest is using for
// its own asset reads and writes. Measured consequence: the guest's own file
// I/O inside onViewRenderJNI stalled, and the main thread ended up parked in a
// kernel sync request with its PC unreadable (census-pcburst: 512/512 sentinel
// while the other five threads read ~100% fine). fclose() already flushes the
// bytes to the filesystem; fsync only adds durability across a power loss,
// which a diagnostic breadcrumb log does not need.
//
// The durability that DOES matter is kept: writeRecoveryMarker() and
// writeGuestBootProgress() below still fsync, because the recovery marker is
// what gates the next launch after a crash.
//
// Cached handle, one fopen("a") per path instead of one per line. Same libnx
// Mutex class of primitive as g_crashFileMutex above, for the same reason: a
// std::mutex on a guest-visible path starved the emulator's scheduler and
// burned 187 s of CPU (measured, noted above g_crashFileMutex). The lock is
// held across the lookup, the fwrite and the flush, so two threads reaching
// this from the main thread, from a pthread_bridge guest worker or from a raw
// threadCreate worker (samplerWorker, alertPumpWorker) can never share one
// stdio cursor.
//
// Why a libnx Mutex and not an atomic spinlock: the spinlock is genuinely one
// cheaper atomic, but its worst case is a holder descheduled by the guest while
// every other thread burns its core spinning. This file already has a measured
// CPU-climb pathology caused by exactly that shape of problem (see the census
// host-CPU numbers quoted in pthread_bridge.cpp:329), and the Switch is
// multi-core with guest workers that get preempted. An uncontended libnx
// Mutex is a single uncontended atomic too; it just does not spin. The saving
// from spinning is not worth an unbounded worst case on a hot path.
//
// Accepted interleaving: none WITHIN a line. Line ORDER across threads is
// still nondeterministic, exactly as it was when each caller had its own
// O_APPEND handle. A line is either written whole or dropped whole; the one
// visible regression is that a line whose fflush fails is now LOST (see the
// error policy below) where before it survived in a handle that fclose might
// still flush. That is the intended trade for a diagnostic log: a dropped
// line is visible as a gap, a torn line is not recoverable at all.
//
// Reopen policy: the cached handle is dropped on ferror() or a failed fflush,
// which is also what happens when the SD card is pulled out from under an open
// handle. The slot keeps the path with file == nullptr, so the NEXT call
// reopens and this one returns false. The function can therefore never latch
// into returning false forever, and a card that comes back recovers on the
// next line. While a card is genuinely gone this costs one failed fopen per
// line -- the old behaviour, not worse.
// FLUSH THE CACHED LOG HANDLE FOR THIS PATH, NOW.
//
// WHY: the loader's diagnostics are written ONCE, at boot, a few dozen lines,
// and the thing they exist to explain is a CRASH.  The log's normal policy
// is to buffer 64 lines and flush in bulk -- which means a crash in the
// middle of the loader takes the loader's OWN lines down with it, and the
// diagnostic that was added precisely for that crash never arrives.
//
// => So the loader flushes its own lines.  The cost is bounded and paid
// once: this runs only during the loader's pass, never per frame, and the
// loader's budget is 320 lines.
//
// A path with no cached handle is not an error: there is nothing to flush.
bool flushGuestBootLog(const char* path) {
    if (path == nullptr) {
        return false;
    }
    mutexLock(&g_logCacheMutex);
    bool ok = true;
    for (size_t index = 0; index < kGuestLogCacheSlots; ++index) {
        GuestLogCacheSlot& slot = g_logCache[index];
        if (!slot.used || slot.file == nullptr ||
            std::strcmp(slot.path, path) != 0) {
            continue;
        }
        ok = std::fflush(slot.file) == 0;
        if (!ok || std::ferror(slot.file) != 0) {
            std::fclose(slot.file);
            slot.file = nullptr;
        }
        break;
    }
    mutexUnlock(&g_logCacheMutex);
    return ok;
}

bool appendGuestBootLine(const char* path, const char* phase,
                         unsigned long long ordinal,
                         unsigned long long target,
                         const char* details) {
    if (path == nullptr) {
        return false;
    }
    // A path longer than the table can hold is not cached at all; it falls
    // through to the old one-shot open/close so it can never be truncated.
    if (std::strlen(path) >= kGuestLogPathMax) {
        std::FILE* once = std::fopen(path, "a");
        if (once == nullptr) {
            return false;
        }
        std::fprintf(once, "phase=%s ordinal=%llu target=%016llx%s%s\n",
                     phase != nullptr && phase[0] != '\0' ? phase : "unknown",
                     ordinal, target, details != nullptr ? " " : "",
                     details != nullptr ? details : "");
        const bool onceFlushed = std::fflush(once) == 0;
        const bool onceClosed = std::fclose(once) == 0;
        return onceFlushed && onceClosed;
    }
    mutexLock(&g_logCacheMutex);
    GuestLogCacheSlot* slot = logCacheSlotLocked(path);
    if (slot->file == nullptr) {
        slot->file = std::fopen(path, "a");
        if (slot->file == nullptr) {
            mutexUnlock(&g_logCacheMutex);
            return false;
        }
        g_logCacheOpens = __atomic_add_fetch(&g_logCacheOpens, 1ULL, __ATOMIC_RELAXED);
        // One startup line, in the same format, in the same file, written on the
        // first line that gets a handle. It is the ONLY line this function adds
        // on its own account: per-line self-logging is what is being fixed here.
        if (__atomic_exchange_n(&g_logCacheAnnounced, 1U, __ATOMIC_RELAXED) == 0) {
            std::fprintf(slot->file,
                         "phase=append-log-cache ordinal=%llu target=%016llx "
                         "slots=%u mode=a lock=libnx-mutex w-mode=uncached "
                         "reopen=ferror-or-fflush-fail\n",
                         0ULL, 0ULL,
                         static_cast<unsigned int>(kGuestLogCacheSlots));
            std::fflush(slot->file);
        }
    } else {
        g_logCacheReuses = __atomic_add_fetch(&g_logCacheReuses, 1ULL, __ATOMIC_RELAXED);
    }
    std::FILE* file = slot->file;
    std::fprintf(file, "phase=%s ordinal=%llu target=%016llx%s%s\n",
                 phase != nullptr && phase[0] != '\0' ? phase : "unknown",
                 ordinal, target, details != nullptr ? " " : "",
                 details != nullptr ? details : "");
    // THE LINE IS NOT FLUSHED ON EVERY CALL, AND THAT IS THE WHOLE POINT.
    //
    // MEASURED 2026-11-10 (rounds fps5 and percall1, the same binary, the
    // same card, the same guest state, differing only in whether the per-call
    // sites log): with the logging on, the port wrote 42 lines a frame and
    // every one of them was an fflush onto the card; with it off, the guest
    // stopped getting past the event map (2,520 frames and no race, against
    // 1,055 frames and a race with it on).
    //
    // ⇒ THE BLOCKING WRITE WAS BOTH THE PORT'S COST AND THE GUEST'S CPU
    // LIFELINE: the card write waits, and the CPU is free during the wait, so
    // the guest's other threads ran in it.  Removing the writes therefore
    // speeds the port up AND starves the guest, and keeping them keeps the
    // guest fed AND costs the port 42 card writes a frame.
    //
    // ⇒ SO THE LINES STAY AND THE WRITES GO: stdio's own buffer takes them
    // and the file is flushed in bulk, which is what kGuestLogFlushLines is
    // for.  The guest's CPU comes from the frame loop's EXPLICIT yield now
    // (see the frame loop in guest_view_probe.cpp), not from the log's
    // latency.
    const unsigned long long pending =
        __atomic_add_fetch(&g_logPendingLines, 1ULL, __ATOMIC_RELAXED);
    bool ok = true;
    if (pending >= kGuestLogFlushLines) {
        __atomic_store_n(&g_logPendingLines, 0ULL, __ATOMIC_RELAXED);
        ok = std::fflush(file) == 0;
        if (!ok || std::ferror(file) != 0) {
            // Still no fsync: reopening is a fresh fopen, not a card sync.
            std::fclose(file);
            slot->file = nullptr;
            g_logCacheReopens =
                __atomic_add_fetch(&g_logCacheReopens, 1ULL, __ATOMIC_RELAXED);
            ok = false;
        }
    }
    mutexUnlock(&g_logCacheMutex);
    return ok;
}

void guestBootLogCacheStats(unsigned long long& opens, unsigned long long& reuses,
                            unsigned long long& reopens,
                            unsigned int& slots) {
    // Intended caller is the existing periodic census/sweep point in
    // pthread_bridge.cpp, not a new timer: read the counters there and drop the
    // reuse/open ratio into the census-sweep details string. Snapshot is not
    // mutually consistent with itself under concurrency, which is fine for a
    // monotonic-shaped counter triple.
    opens = __atomic_load_n(&g_logCacheOpens, __ATOMIC_RELAXED);
    reuses = __atomic_load_n(&g_logCacheReuses, __ATOMIC_RELAXED);
    reopens = __atomic_load_n(&g_logCacheReopens, __ATOMIC_RELAXED);
    slots = static_cast<unsigned int>(kGuestLogCacheSlots);
}

bool readGuestBootProgress(const char* path, char* out, unsigned long capacity) {
    if (out != nullptr && capacity > 0) {
        out[0] = '\0';
    }
    if (path == nullptr || out == nullptr || capacity == 0) {
        return false;
    }
    std::FILE* file = std::fopen(path, "r");
    if (file == nullptr) {
        return false;
    }
    const size_t read = std::fread(out, 1, capacity - 1, file);
    out[read] = '\0';
    std::fclose(file);
    // Trim a single trailing newline so the string prints cleanly in the UI.
    for (size_t index = read; index > 0; --index) {
        if (out[index - 1] == '\n' || out[index - 1] == '\r') {
            out[index - 1] = '\0';
        } else {
            break;
        }
    }
    return read > 0;
}

void clearGuestBootProgress(const char* path) {
    if (path != nullptr && recoveryMarkerExists(path)) {
        std::remove(path);
    }
}

} // namespace rr3
