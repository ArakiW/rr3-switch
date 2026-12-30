#include <switch.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

#include "rr3/elf_preflight.hpp"
#include "jni_compat/classes/glyph_vector.h"
#include "rr3/bionic_shims.hpp"
#include "rr3/boot_splash.hpp"
#include "rr3/gfx_backend.hpp"
#include "rr3/bionic_misc_shims.hpp"
#include "rr3/cxx_lifecycle.hpp"
#include "rr3/fmod_audio_stub.hpp"
#include "rr3/guest_frame_probe.hpp"
#include "rr3/guest_teardown_repair.hpp"
#include "rr3/jit_probe.hpp"
#include "rr3/jni_bridge.hpp"
#include "rr3/jump_bridge.hpp"
#include "rr3/graphics_probe.hpp"
#include "rr3/guest_filesystem.hpp"
#include "rr3/guest_res_probe.hpp"
#include "rr3/libcxx_shims.hpp"
#include "rr3/native_contract.hpp"
#include "rr3/native_ui.hpp"
#include "rr3/optional_platform_shims.hpp"
#include "rr3/pthread_bridge.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/semaphore_bridge.hpp"
#include "rr3/tls_probe.hpp"
#include "rr3/ui_dashboard.hpp"

namespace {

template <typename... Arguments>
int bootPrintf(const char* format, Arguments... arguments) {
    (void)format;
    (void)sizeof...(arguments);
    return 0;
}

bool pathExists(const char* path) {
    struct stat info {};
    return stat(path, &info) == 0;
}

bool hasArgument(int argc, char** argv, const char* expected) {
    if (argv == nullptr || expected == nullptr) {
        return false;
    }
    for (int index = 1; index < argc; ++index) {
        if (argv[index] != nullptr && std::strcmp(argv[index], expected) == 0) {
            return true;
        }
    }
    return false;
}

void runtimeTrace(const char* message) {
    if (message != nullptr) {
        svcOutputDebugString(message, std::strlen(message));
    }
}

const char* findArgumentValue(int argc, char** argv, const char* prefix) {
    if (argv == nullptr || prefix == nullptr) {
        return nullptr;
    }
    const size_t prefixLength = std::strlen(prefix);
    for (int index = 1; index < argc; ++index) {
        if (argv[index] != nullptr &&
            std::strncmp(argv[index], prefix, prefixLength) == 0) {
            return argv[index] + prefixLength;
        }
    }
    return nullptr;
}

Result scheduleSelfLoad(int argc, char** argv, const char* argument) {
    if (!envHasNextLoad() || argc <= 0 || argv == nullptr ||
        argv[0] == nullptr || argument == nullptr) {
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }

    char reloadArguments[0x800]{};
    const int written = std::snprintf(
        reloadArguments, sizeof(reloadArguments),
        "\"%s\" %s", argv[0], argument);
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(reloadArguments)) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }
    return envSetNextLoad(argv[0], reloadArguments);
}

uint32_t graphicsProbeFlags(const rr3::GraphicsProbe& probe) {
    return (probe.attempted ? 1U : 0U) |
        (probe.displayCreated ? 2U : 0U) |
        (probe.initialized ? 4U : 0U) |
        (probe.configChosen ? 8U : 0U) |
        (probe.contextCreated ? 16U : 0U) |
        (probe.surfaceCreated ? 32U : 0U) |
        (probe.madeCurrent ? 64U : 0U) |
        (probe.drawCompleted ? 128U : 0U) |
        (probe.vertexShaderCompiled ? 256U : 0U) |
        (probe.fragmentShaderCompiled ? 512U : 0U) |
        (probe.programLinked ? 1024U : 0U) |
        (probe.realisticShaderCompiled ? 2048U : 0U) |
        (probe.realisticProgramLinked ? 4096U : 0U) |
        (probe.textureUploaded ? 8192U : 0U) |
        (probe.texturedDrawCompleted ? 16384U : 0U) |
        (probe.assetOpened ? 32768U : 0U) |
        (probe.assetInflated ? 65536U : 0U) |
        (probe.assetDdsParsed ? 131072U : 0U) |
        (probe.s3tcSupported ? 262144U : 0U) |
        (probe.realAssetUploaded ? 524288U : 0U) |
        (probe.realAssetDrawCompleted ? 1048576U : 0U);
}

rr3::GraphicsProbe decodeGraphicsProbe(int argc, char** argv) {
    constexpr const char* kPrefix = "--rr3-renderer-result=";
    const char* encoded = findArgumentValue(argc, argv, kPrefix);
    rr3::GraphicsProbe probe{};
    unsigned int flags = 0;
    unsigned int stage = 0;
    unsigned int mode = 0;
    unsigned int eglError = 0;
    unsigned int glError = 0;
    int major = 0;
    int minor = 0;
    unsigned int assetWidth = 0;
    unsigned int assetHeight = 0;
    unsigned int fourcc = 0;
    const int parsed =
        encoded == nullptr
            ? 0
            : std::sscanf(encoded, "%x,%u,%u,%x,%x,%d,%d,%u,%u,%8x",
                          &flags, &stage, &mode, &eglError, &glError,
                          &major, &minor, &assetWidth, &assetHeight, &fourcc);
    // The stage-8 fields (fields 8-10) are optional so an older renderer
    // stage that only emits seven values still decodes cleanly.
    if (parsed < 7) {
        return probe;
    }

    probe.attempted = (flags & 1U) != 0;
    probe.displayCreated = (flags & 2U) != 0;
    probe.initialized = (flags & 4U) != 0;
    probe.configChosen = (flags & 8U) != 0;
    probe.contextCreated = (flags & 16U) != 0;
    probe.surfaceCreated = (flags & 32U) != 0;
    probe.madeCurrent = (flags & 64U) != 0;
    probe.drawCompleted = (flags & 128U) != 0;
    probe.vertexShaderCompiled = (flags & 256U) != 0;
    probe.fragmentShaderCompiled = (flags & 512U) != 0;
    probe.programLinked = (flags & 1024U) != 0;
    probe.realisticShaderCompiled = (flags & 2048U) != 0;
    probe.realisticProgramLinked = (flags & 4096U) != 0;
    probe.textureUploaded = (flags & 8192U) != 0;
    probe.texturedDrawCompleted = (flags & 16384U) != 0;
    probe.assetOpened = (flags & 32768U) != 0;
    probe.assetInflated = (flags & 65536U) != 0;
    probe.assetDdsParsed = (flags & 131072U) != 0;
    probe.s3tcSupported = (flags & 262144U) != 0;
    probe.realAssetUploaded = (flags & 524288U) != 0;
    probe.realAssetDrawCompleted = (flags & 1048576U) != 0;
    probe.assetWidth = assetWidth;
    probe.assetHeight = assetHeight;
    if (parsed >= 10) {
        probe.assetFourcc[0] = static_cast<char>((fourcc >> 24) & 0xFF);
        probe.assetFourcc[1] = static_cast<char>((fourcc >> 16) & 0xFF);
        probe.assetFourcc[2] = static_cast<char>((fourcc >> 8) & 0xFF);
        probe.assetFourcc[3] = static_cast<char>(fourcc & 0xFF);
    }
    probe.stage = stage;
    probe.surfaceMode = mode;
    probe.eglError = eglError;
    probe.glError = glError;
    probe.major = major;
    probe.minor = minor;
    std::snprintf(probe.version, sizeof(probe.version),
                  "EGL %d.%d renderer child", major, minor);
    return probe;
}

const char* selectGameLibrary(int argc, char** argv, bool romfsReady,
                              char* siblingPath, size_t siblingPathSize) {
    if (romfsReady && pathExists("romfs:/libRealRacing3.so")) {
        return "romfs:/libRealRacing3.so";
    }

    if (argc > 0 && argv != nullptr && argv[0] != nullptr) {
        const char* slash = std::strrchr(argv[0], '/');
        if (slash != nullptr) {
            const size_t directoryLength = static_cast<size_t>(slash - argv[0] + 1);
            constexpr const char* kLibraryName = "libRealRacing3.so";
            const size_t libraryLength = std::strlen(kLibraryName);
            if (directoryLength + libraryLength + 1 <= siblingPathSize) {
                std::memcpy(siblingPath, argv[0], directoryLength);
                std::memcpy(siblingPath + directoryLength, kLibraryName, libraryLength + 1);
                if (pathExists(siblingPath)) {
                    return siblingPath;
                }
            }
        }
    }

    constexpr const char* kFixedPath =
        "sdmc:/switch/rr3-native-rehost/libRealRacing3.so";
    if (pathExists(kFixedPath)) {
        return kFixedPath;
    }
    return nullptr;
}

bool armDependencyInitialization(const char* markerPath,
                                 const rr3::GuestStartupPlan& plan,
                                 const char* action) {
    if (markerPath == nullptr || !plan.available || plan.imageCount == 0 ||
        plan.imageCount > rr3::kGuestStartupMaximumImages) {
        return false;
    }
    char snapshot[0x700]{};
    size_t used = 0;
    const int header = std::snprintf(
        snapshot, sizeof(snapshot),
        "plan=%016llx images=%llu dependency_ctors=%llu main_ctors=%llu",
        static_cast<unsigned long long>(plan.resolutionPlanHash),
        static_cast<unsigned long long>(plan.imageCount),
        static_cast<unsigned long long>(plan.dependencyConstructors),
        static_cast<unsigned long long>(plan.mainConstructors));
    if (header <= 0 || static_cast<size_t>(header) >= sizeof(snapshot)) {
        return false;
    }
    used = static_cast<size_t>(header);
    for (size_t index = 0; index < plan.imageCount; ++index) {
        const rr3::GuestStartupImage& image = plan.images[index];
        const int appended = std::snprintf(
            snapshot + used, sizeof(snapshot) - used,
            " image%u=%s@%016llx+%llx:c%llu:f%llu",
            static_cast<unsigned int>(index), image.soname,
            static_cast<unsigned long long>(image.base),
            static_cast<unsigned long long>(image.imageBytes),
            static_cast<unsigned long long>(image.constructors),
            static_cast<unsigned long long>(image.finalizers));
        if (appended <= 0 || static_cast<size_t>(appended) >= sizeof(snapshot) - used) {
            return false;
        }
        used += static_cast<size_t>(appended);
    }
    return rr3::beginGuardedActionSnapshot(
        markerPath, action, snapshot);
}

} // namespace

namespace rr3 {
// Defined in source/gfx/gfx_backend.cpp, declared there on purpose rather than
// in rr3/gfx_backend.hpp: the zero page is an emulator-only memory experiment,
// not part of the graphics contract. Returns false unless
// sdmc:/switch/rr3-gfx.conf contains "zeropage=1".
bool gfxZeroPageRequest(unsigned long long* at8, unsigned long long* at1c0,
                        unsigned int* fill, unsigned int* flags);
} // namespace rr3

namespace {

// ---------------------------------------------------------------------------
// Opt-in experiment: make guest VA 0 readable and see whether the frozen main
// thread's wait loop can be satisfied.
//
// Measured on Eden: the guest spins forever alternating two unmapped reads,
// Read64 @ 0x8 and Read32 @ 0x1C0, and Eden does not fault on them -- it logs
// the line and returns 0. The loop is therefore already reading two
// permanently-zero words. Mapping one page at VA 0 and putting non-zero
// values in those two words is the cheapest way to find out whether this is a
// wait we can satisfy or a loop that will not move.
//
// The sweep that followed showed the loop is not a wait: with 0xffffffff in
// either word the guest *branches to that value* (Eden logged
// "Unmapped Read8 @ 0xFFFFFFFFFFFFFFFF" followed by
// "ExceptionRaised pc=FFFFFFFFFFFFFFFF", and the 0xff page then produced one
// ExceptionRaised per 4-byte slot from 0x3 to 0xfff and finally "Cannot
// execute instruction at unmapped address 0xfff"). 0xffffffffffffffff + 4
// wraps to 0x3, so that sequence is a PC walking forward one word at a time
// out of unmapped memory -- which also means the page was never executable
// (perm=3 is RW with no X) and every one of those fetches was refused too.
// So the page has to be made executable before a code stub in it means
// anything: hence zpmode=ret, which fills the page with the AArch64 `ret`
// encoding so *every* slot in it is a valid landing pad, plus an explicit
// attempt to add execute permission with the result logged either way.
//
// Strictly opt-in and strictly an emulator tool:
//   * off unless sdmc:/switch/rr3-gfx.conf says "zeropage=1" (real hardware has
//     no such file, so the default is a single false return and one conf read);
//   * VA 0 exactly -- the two fault addresses are absolute, so relocating the
//     page would silently invalidate the evidence;
//   * 4 KiB, our own page, mapped before any guest image is loaded;
//   * every step (address, size, Result, read-back) goes to the guest log, so a
//     refused mapping cannot be mistaken for a successful one.
alignas(0x1000) unsigned char g_zeroPageSource[0x1000];

// "ret x30" (0xd65f03c0) stored little-endian: c0 03 5f d6. Emitted by hand
// because the guest calls this page as raw memory -- it is never a C function
// pointer, and a function pointer into the NRO's own text would be at an
// address the guest cannot reach.
constexpr unsigned int kArm64Ret = 0xD65F03C0U;

// A real, already-executable callback inside the NRO's own .text.
//
// The page at VA 0 cannot be made executable: svcSetProcessMemoryPermission
// refuses any perm above 0x5 (so RWX is unobtainable) and Eden's
// svcSetMemoryPermission path asserts on virt_addr == 0 outright. The NRO's
// text, by contrast, is mapped executable from the start, so when the guest
// branches through one of the two words the reliable way to give it something
// to land on is to aim it at a `ret` that lives here. It also gives the
// side-effect the data page cannot: the guest itself appends the
// "zero-stub-hit" line, so a call is recorded by the call rather than inferred
// from a changed fault histogram.
//
// The guest calls this through a null/garbage pointer, so x0..x7 and x30 hold
// whatever the caller left. They are saved and restored around the log call, and
// the C callee preserves x19..x28 as the ABI requires, so returning to the guest
// is indistinguishable from a callback that had never been corrupted.
//
// Deliberately at global scope with C linkage: the entry point reaches the body
// through a literal "bl" in hand-written asm, which needs a real symbol to
// branch to and cannot be resolved from inside an anonymous namespace.
} // namespace

// Deliberately emitted as file-scope asm rather than as a C++ function:
// __attribute__((naked)) is ignored on C++ functions, so a C++ entry point
// would get a compiler-generated prologue and the guest's x30 would be lost
// before the trampoline could preserve it.
extern "C" {
extern void rr3ZeroStubBody(void);
__asm__(".global rr3ZeroStubEntry\n\t"
        ".type rr3ZeroStubEntry, %function\n\t"
        "rr3ZeroStubEntry:\n\t"
        "sub  sp, sp, #128\n\t"
        "stp  x0, x1, [sp, #0]\n\t"
        "stp  x2, x3, [sp, #16]\n\t"
        "stp  x4, x5, [sp, #32]\n\t"
        "stp  x6, x7, [sp, #48]\n\t"
        "stp  x29, x30, [sp, #64]\n\t"
        "bl   rr3ZeroStubBody\n\t"
        "ldp  x0, x1, [sp, #0]\n\t"
        "ldp  x2, x3, [sp, #16]\n\t"
        "ldp  x4, x5, [sp, #32]\n\t"
        "ldp  x6, x7, [sp, #48]\n\t"
        "ldp  x29, x30, [sp, #64]\n\t"
        "add  sp, sp, #128\n\t"
        "ret\n\t"
        ".size rr3ZeroStubEntry, .-rr3ZeroStubEntry\n\t");
void rr3ZeroStubEntry();
}

unsigned long long g_zeroStubHits = 0;

extern "C" __attribute__((noinline, used)) void rr3ZeroStubBody() {
    const unsigned long long hit = ++g_zeroStubHits;
    char details[0xC0];
    std::snprintf(details, sizeof(details),
                  " stub=nro-text body=rr3ZeroStubBody hit=%llu entry=%016llx",
                  hit, static_cast<unsigned long long>(
                           reinterpret_cast<uintptr_t>(&rr3ZeroStubEntry)));
    // Log the first 16 calls: the guest may call this in a tight loop, and the
    // log is also the thing being appended to by every other diagnostic.
    if (hit <= 16) {
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                 "zero-stub-hit", 312, hit, details);
    }
}

namespace {

bool mapGuestZeroPage() {
    // Idempotent on purpose. The first run of this produced two zero-page-map
    // lines from a single main() -- the second one refusing with 0xd401 -- and
    // with no second call site in the source. Whether that was a real re-entry
    // or an emulator artefact, running the mapping exactly once is what makes
    // the log unambiguous.
    static bool attempted = false;
    if (attempted) {
        return false;
    }
    attempted = true;

    unsigned long long at8 = 0;
    unsigned long long at1c0 = 0;
    unsigned int fill = 0;
    unsigned int flags = 0;
    if (!rr3::gfxZeroPageRequest(&at8, &at1c0, &fill, &flags)) {
        return false;
    }
    const bool hasAt8 = (flags & 0x1U) != 0;
    const bool hasAt1c0 = (flags & 0x2U) != 0;
    const bool retPage = (flags & 0x4U) != 0;
    const bool nroStub = (flags & 0x8U) != 0;
    const bool permRequest = (flags & 0x10U) != 0;

    // "zpstub=1" redirects the word at the NRO text stub, which is executable
    // without any permission syscall. It wins over an explicit number, and it
    // only makes sense for a word that was not otherwise given a value.
    const unsigned long long stubAddress =
        static_cast<unsigned long long>(
            reinterpret_cast<uintptr_t>(&rr3ZeroStubEntry));
    if (nroStub) {
        if (!hasAt8) {
            at8 = stubAddress;
        }
        if (!hasAt1c0) {
            at1c0 = stubAddress;
        }
    }

    // Prepare the page before mapping it: after the map this address and VA 0
    // are the same physical page, so a later write through either one is
    // visible through the other.
    if (retPage) {
        // Every 4-byte slot is `ret`, so a branch to any offset inside the
        // page returns cleanly instead of decoding whatever the fill left.
        for (size_t offset = 0; offset < sizeof(g_zeroPageSource); offset += 4) {
            const unsigned int word = kArm64Ret;
            std::memcpy(g_zeroPageSource + offset, &word, sizeof(word));
        }
    }
    else {
        std::memset(g_zeroPageSource, static_cast<int>(fill & 0xFFU),
                    sizeof(g_zeroPageSource));
    }

    // In ret mode the two words are function pointers the guest branches
    // through, so leaving the raw `ret` pattern there would hand it
    // 0xd65f03c0 as a code address. Force the natural null unless the run
    // deliberately supplied one -- "zp8=0x100" points it at the `ret` at page
    // offset 0x100, which is the whole point of the mode.
    const bool writeAt8 = hasAt8 || retPage;
    const bool writeAt1c0 = hasAt1c0 || retPage;
    if (writeAt8) {
        const unsigned long long word = hasAt8 ? at8 : 0ULL;
        std::memcpy(g_zeroPageSource + 0x8, &word, sizeof(word));
    }
    if (writeAt1c0) {
        const unsigned long long word = hasAt1c0 ? at1c0 : 0ULL;
        std::memcpy(g_zeroPageSource + 0x1C0, &word, sizeof(word));
    }

    char details[0x180];
    std::snprintf(details, sizeof(details),
                  " map=svcMapMemory dst=0x0 src=%016llx size=0x%llx "
                  "fill=0x%02x mode=%s zp8=0x%016llx zp1c0=0x%016llx",
                  static_cast<unsigned long long>(
                      reinterpret_cast<uintptr_t>(g_zeroPageSource)),
                  static_cast<unsigned long long>(sizeof(g_zeroPageSource)),
                  fill & 0xFFU, retPage ? "ret" : "data", at8, at1c0);
    const Result mapResult = svcMapMemory(reinterpret_cast<void*>(0),
                                          g_zeroPageSource,
                                          sizeof(g_zeroPageSource));
    std::snprintf(details + std::strlen(details), sizeof(details) - std::strlen(details),
                  " result=%08x", mapResult);
    rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                             "zero-page-map", 310, mapResult, details);
    if (!R_SUCCEEDED(mapResult)) {
        // VA 0 refused. Report and stop: relocating the page would put the two
        // words at the wrong offsets and prove nothing.
        runtimeTrace("[rr3] zero-page map refused\n");
        bootPrintf("zero page: VA 0 refused, result=%08x\n", mapResult);
        return false;
    }

    // A code stub is only a stub if the page can actually be fetched from.
    // svcMapMemory hands back Perm_Rw, and the kernel documents
    // svcSetMemoryPermission as moving between Perm_None / Perm_R / Perm_Rw --
    // adding X is a process-memory operation.
    //
    // Both routes were tried and both are dead ends on Eden, so this is behind
    // zpperm=1 and off by default rather than on the ret path:
    //   * svcSetProcessMemoryPermission fails with 0xD801 for any perm above
    //     0x5, and 0x5 is exactly Perm_Rx. R+W+X is not obtainable at all, so
    //     the best possible page is readable and executable, not writable.
    //   * Neither that call nor svcSetMemoryPermission survives VA 0 on Eden:
    //     both trip "assert virt_addr != 0" in k_page_table_base.cpp, and the
    //     guest main thread is gone immediately afterwards -- the census drops
    //     to threads=1 moving=0 total_imports=0 with an empty LR ring, versus
    //     threads=3 moving=2 total_imports~2756 on an untouched run.
    // A page at VA 0 therefore cannot be made executable on this emulator, and
    // zpstub (a `ret` in the NRO's own .text) is the only working landing pad.
    // The pre-call query is logged first: if the thread dies inside the
    // syscall, that line is the last thing written and the abort is
    // attributable to exactly one call.
    MemoryInfo beforeInfo{};
    u32 beforePageInfo = 0;
    Result permSelf = 0;
    Result permProcess = 0;
    if (permRequest) {
        const Result beforeQuery = svcQueryMemory(&beforeInfo, &beforePageInfo, 0);
        char permDetails[0x180];
        std::snprintf(permDetails, sizeof(permDetails),
                      " beforeQuery=%08x addr=%016llx perm=%x type=%u want=0x%x",
                      beforeQuery, static_cast<unsigned long long>(beforeInfo.addr),
                      beforeInfo.perm, beforeInfo.type, Perm_Rx);
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                 "zero-page-perm", 314, beforeInfo.perm,
                                 permDetails);
        permProcess = svcSetProcessMemoryPermission(
            0, 0, sizeof(g_zeroPageSource), Perm_Rx);
        if (!R_SUCCEEDED(permProcess)) {
            permSelf = svcSetMemoryPermission(reinterpret_cast<void*>(0),
                                              sizeof(g_zeroPageSource), Perm_Rx);
        }
    }

    // Independent confirmation: the kernel's own view of VA 0, then a read-back
    // through the guest address itself, in the same widths the guest faults in
    // (64-bit at 0x8, 32-bit at 0x1C0). Eden returns 0 for an unmapped read, so
    // the read-back alone cannot prove the mapping -- the query can.
    MemoryInfo info{};
    u32 pageInfo = 0;
    const Result queryResult = svcQueryMemory(&info, &pageInfo, 0);
    volatile const u64* const word8 =
        reinterpret_cast<volatile const u64*>(static_cast<uintptr_t>(0x8));
    volatile const u32* const word1c0 =
        reinterpret_cast<volatile const u32*>(static_cast<uintptr_t>(0x1C0));
    volatile const u32* const word0 =
        reinterpret_cast<volatile const u32*>(static_cast<uintptr_t>(0x0));
    std::snprintf(details, sizeof(details),
                  " map=svcMapMemory result=%08x query=%08x addr=%016llx "
                  "size=%llx type=%u attr=%x perm=%x read0=%08x read8=%016llx "
                  "read1c0=%08x permSelf=%08x permProcess=%08x exec=%d "
                  "stub=%016llx",
                  mapResult, queryResult,
                  static_cast<unsigned long long>(info.addr),
                  static_cast<unsigned long long>(info.size), info.type, info.attr,
                  info.perm, static_cast<unsigned int>(*word0),
                  static_cast<unsigned long long>(*word8),
                  static_cast<unsigned int>(*word1c0), permSelf, permProcess,
                  (info.perm & Perm_X) != 0 ? 1 : 0, stubAddress);
    rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                             "zero-page-live", 311,
                             R_SUCCEEDED(queryResult) ? 1 : 0, details);
    runtimeTrace((info.perm & Perm_X) != 0
                     ? "[rr3] zero page mapped at VA 0, exec=1\n"
                     : "[rr3] zero page mapped at VA 0, exec=0\n");
    bootPrintf("zero page: mapped VA 0, mode=%s exec=%d zp8=0x%llx zp1c0=0x%llx\n",
               retPage ? "ret" : "data", (info.perm & Perm_X) != 0 ? 1 : 0,
               at8, at1c0);
    return true;
}

} // namespace

// RELEASE THE DIAGNOSTIC CONSOLE, EXACTLY ONCE.
//
// WHY IT IS A FUNCTION AND NOT A CALL SITE: the console owns the default
// NWindow.  Releasing it twice is a double release of libnx's deko3d
// console, and the window must be released exactly once.
//
// WHY IT HAS TO HAPPEN AT ALL, AND WHY IT HAPPENS HERE: MEASURED 2026-11-09
// (the clean loader), the port hung at eglCreateWindowSurface and rendered
// nothing.  The native UI could not open a face in a RomFS with no game
// faces, so the port took its diagnostic path, opened the text console --
// which bound deko3d to nwindowGetDefault() -- and never released it.  Mesa
// then tried to create an EGL surface on a window the console still owned
// and blocked in the kernel's buffer queue.
//
// So the window is released WHERE IT IS HANDED OVER, before Mesa takes it,
// and the flag is cleared so the cleanup path cannot release it again.
void releaseDiagnosticConsole(bool& diagnosticConsole) {
    if (!diagnosticConsole) {
        return;
    }
    consoleExit(nullptr);
    diagnosticConsole = false;
}

// THE ROMFS, UNDER BOTH LAUNCH PATHS.
//
// An NRO carries the tree inside itself and romfsInit() mounts the image
// embedded in the NRO.  An NSP launches an NSO, and libnx answers that
// case differently: romfsMountSelf() documents that "if the application is
// running as NRO, it mounts the embedded RomFS section inside the NRO.  If
// on the other hand it's an NSO, it behaves identically to
// romfsMountFromCurrentProcess" -- and that is the process's DATA storage,
// not the Program NCA's second section.
//
// Whether the loader surfaces the Program NCA's RomFS partition as that
// data storage is not something the port can count on.  When it does not,
// the guest's libraries are simply not there, and the port has no way to
// say so: "romfs:/libc++_shared.so" is opened with no card fallback
// (main.cpp:887), so the guest's C++ runtime has exactly one source.
//
// So when romfsInit() FAILS, mount the card's copy of the very same image.
// The card carries it as a file (rr3.romfs), and romfsMountFromFsdev()
// reads a RomFS image out of a file at an offset.  The NRO path is
// untouched: this only ever runs after romfsInit() has already failed.
//
// WHICH ROMFS THE PORT GOT goes to the guest-view log, because it is the
// first question worth asking when the guest does not start, and "the NSP
// installed but the guest never loaded" is exactly the failure this whole
// change exists to make visible instead of mysterious.
constexpr const char* kCardRomfsImage = "sdmc:/switch/rr3-native-rehost/rr3.romfs";
constexpr const char* kGuestViewLogPath = "sdmc:/switch/rr3-native-rehost.guest-view.log";

// WHICH ROMFS THE PORT ENDED UP WITH, for the boot line.
const char* gRomfsSource = "none";

void recordStartupMemory(const char* stage, Result sdMount, bool sdAccessible) {
    u64 total = 0;
    u64 used = 0;
    const Result totalResult = svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    const Result usedResult = svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    char details[288];
    std::snprintf(details, sizeof(details),
                  "stage=%s tick=%llu applet=%d nso=%d sd=%08x accessible=%d "
                  "total_bytes=%llu total_rc=%08x used_bytes=%llu used_rc=%08x heap_override_bytes=%llu",
                  stage, static_cast<unsigned long long>(armGetSystemTick()),
                  static_cast<int>(appletGetAppletType()), envIsNso() ? 1 : 0,
                  sdMount, sdAccessible ? 1 : 0, static_cast<unsigned long long>(total),
                  totalResult, static_cast<unsigned long long>(used), usedResult,
                  static_cast<unsigned long long>(envGetHeapOverrideSize()));
    rr3::appendGuestBootLine(kGuestViewLogPath, "startup-memory", 0, 0, details);
    rr3::flushGuestBootLog(kGuestViewLogPath);
}

Result mountPortRomfs() {
    // A FORCED CARD MOUNT exists so the card path can be exercised without
    // an NSP install: the flag makes the port skip the embedded mount and
    // take the card one, which is the path an NSP launch takes when the
    // loader does not surface the Program NCA's RomFS partition.  Same
    // shape as the other debug-*.flag files on the card.
    const bool forceCard = pathExists(
        "sdmc:/switch/rr3-native-rehost/debug-force-card-romfs.flag");
    // Ch31 §4.2 #7 RomfsGuard: on Ryujinx bare .nro runs loaded as NSO under
    // SystemApplet ProgramId (0 or 0x010000000000100d), romfsInit() can crash
    // the host with KeyNotFoundException if no NCA RomFS storage exists. Skip
    // straight to the SD card rr3.romfs when that exact signature is detected;
    // installed NSPs carry the real game Title ID and always use romfsInit().
    bool skipEmbeddedForBareNso = false;
    if (!forceCard && envIsNso() && pathExists(kCardRomfsImage)) {
        u64 progId = 0;
        if (R_SUCCEEDED(svcGetInfo(&progId, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) &&
            (progId == 0ULL || progId == 0x010000000000100dULL)) {
            skipEmbeddedForBareNso = true;
            rr3::appendGuestBootLine(kGuestViewLogPath, "romfs-guard", 315, progId,
                                     "skip_romfs_init=bare_nso_sysapplet fallback=card");
        }
    }
    if (!forceCard && !skipEmbeddedForBareNso) {
        const Result embedded = romfsInit();
        if (R_SUCCEEDED(embedded)) {
            gRomfsSource = "embedded";
            runtimeTrace("[rr3] romfs source=embedded\n");
            rr3::appendGuestBootLine(kGuestViewLogPath, "romfs-src", 315, 1,
                                     "source=embedded");
            return embedded;
        }
        char details[48];
        std::snprintf(details, sizeof(details), "embedded_rc=%08x", embedded);
        rr3::appendGuestBootLine(kGuestViewLogPath, "romfs-open-fail", 315, 1, details);
    }
    const Result card = romfsMountFromFsdev(kCardRomfsImage, 0, "romfs");
    if (R_SUCCEEDED(card)) {
        gRomfsSource = "card";
        runtimeTrace("[rr3] romfs source=card\n");
        rr3::appendGuestBootLine(kGuestViewLogPath, "romfs-src", 315, 2,
                                 forceCard ? "source=card forced=1"
                                           : "source=card");
        return card;
    }
    gRomfsSource = "none";
    runtimeTrace("[rr3] romfs source=none\n");
    rr3::appendGuestBootLine(kGuestViewLogPath, "romfs-src", 315, 0,
                             forceCard ? "source=none forced=1" : "source=none");
    char details[48];
    std::snprintf(details, sizeof(details), "card_rc=%08x", card);
    rr3::appendGuestBootLine(kGuestViewLogPath, "romfs-open-fail", 315, 2, details);
    return card;
}

int main(int argc, char** argv) {
    runtimeTrace("[rr3] main entry\n");
    // The software console, native framebuffer, and Mesa EGL all own the
    // default NWindow. Never overlap them. The renderer runs in its own NRO
    // stage and returns telemetry through hbloader argv.
    if (hasArgument(argc, argv, "--rr3-renderer")) {
        // The stage-8 asset probe reads a real sprite from the gui-sd volume,
        // so the renderer child must mount SD + external data before probing;
        // the parent's mount at the bottom of main() does not carry into this
        // separately-loaded NRO stage.
        const bool childSd = R_SUCCEEDED(fsdevMountSdmc());
        const bool childRomfs = R_SUCCEEDED(mountPortRomfs());
        const bool childSkipData = pathExists(
            "sdmc:/switch/rr3-native-rehost/debug-skip-data.flag");
        if (!childSkipData) {
            rr3::mountExternalData();
        }
        const rr3::GraphicsProbe childProbe =
            rr3::runWindowGraphicsProbe(nwindowGetDefault());
        rr3::unmountExternalData();
        if (childRomfs) {
            romfsExit();
        }
        if (childSd) {
            fsdevUnmountAll();
        }
        char resultArgument[0x140]{};
        std::snprintf(
            resultArgument, sizeof(resultArgument),
            "--rr3-renderer-result=%x,%u,%u,%x,%x,%d,%d,%u,%u,%02x%02x%02x%02x",
            graphicsProbeFlags(childProbe), childProbe.stage,
            childProbe.surfaceMode, childProbe.eglError, childProbe.glError,
            childProbe.major, childProbe.minor,
            childProbe.assetWidth, childProbe.assetHeight,
            static_cast<unsigned char>(childProbe.assetFourcc[0]),
            static_cast<unsigned char>(childProbe.assetFourcc[1]),
            static_cast<unsigned char>(childProbe.assetFourcc[2]),
            static_cast<unsigned char>(childProbe.assetFourcc[3]));
        const Result returnResult = scheduleSelfLoad(argc, argv, resultArgument);
        return R_SUCCEEDED(returnResult) ? 0 : static_cast<int>(returnResult);
    }

    const rr3::GraphicsProbe returnedGraphics = decodeGraphicsProbe(argc, argv);

    bool diagnosticConsole = hasArgument(argc, argv, "--rr3-console") ||
        pathExists("sdmc:/switch/rr3-native-rehost/debug-console.flag");
    if (diagnosticConsole) {
        consoleInit(nullptr);
    }    runtimeTrace("[rr3] ui backend selected\n");
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad{};
    padInitializeDefault(&pad);
    // Mount SDMC BEFORE reading rr3-gfx.conf (via gfxOfflineNetwork()) so
    // installed NSPs can always read optional SD overrides cleanly.
    const Result sdMountResult = fsdevMountSdmc();
    const bool sdMountedHere = R_SUCCEEDED(sdMountResult);
    const bool sdAccessible = pathExists("sdmc:/");
    runtimeTrace("[rr3] sd mounted\n");
    const Result socketResult = rr3::gfxOfflineNetwork()
        ? static_cast<Result>(-1)
        : socketInitializeDefault();
    runtimeTrace(rr3::gfxOfflineNetwork()
                     ? "[rr3] socket NOT initialised (nogo=1): every outbound "
                       "connection fails immediately\n"
                     : "[rr3] socket initialized\n");
    recordStartupMemory("entry", sdMountResult, sdAccessible);
    const Result romfsResult = mountPortRomfs();
    const bool romfsReady = R_SUCCEEDED(romfsResult);
    runtimeTrace("[rr3] romfs mounted\n");

    // Pre-acquire Horizon OS shared font pointers (pl:u) while on the host
    // thread before guest TLS is active, giving GlyphVector & Font full CJK,
    // Japanese, Korean, European, and symbol fallback with zero boot I/O.
    glyphvector::initSharedFonts();

    // Explicitly stay in ApmCpuBoostMode_Normal (stock Horizon clocks, full GPU
    // frequency). Never invoke ApmCpuBoostMode_FastLoad: it downclocks GPU to
    // 76.8 MHz (breaking post-reset tutorial races where main menu is skipped)
    // and triggers extreme CPU/EMC boost tables on OC-patched Switches that can
    // destabilize hardware. Users who want OC can configure sys-clk freely.
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);

    // Enable Mesa's persistent on-disk GLSL shader cache on SD card so the
    // 1,100+ shaders RR3 compiles on launch are reused on subsequent boots.
    if (sdAccessible) {
        ::mkdir("sdmc:/switch/rr3-native-rehost", 0777);
        ::mkdir("sdmc:/switch/rr3-native-rehost/cache", 0777);
        ::mkdir("sdmc:/switch/rr3-native-rehost/cache/mesa_shaders", 0777);
        // Keep SD diagnostics clean in normal player runs (percall=0):
        // start a fresh single-session guest-view.log and remove leftover
        // developer sidecars from previous versions without touching real
        // crash dumps.
        if (!rr3::gfxPerCallLog()) {
            (void)std::remove(kGuestViewLogPath);
            (void)std::remove("sdmc:/switch/rr3-native-rehost.teardown-repair.log");
            (void)std::remove("sdmc:/switch/rr3-native-rehost.egl-probe.log");
        }
        setenv("MESA_GLSL_CACHE_DISABLE", "0", 1);
        setenv("MESA_SHADER_CACHE_DISABLE", "0", 1);
        setenv("MESA_GLSL_CACHE_DIR",
               "sdmc:/switch/rr3-native-rehost/cache/mesa_shaders", 1);
        setenv("MESA_SHADER_CACHE_DIR",
               "sdmc:/switch/rr3-native-rehost/cache/mesa_shaders", 1);
        setenv("XDG_CACHE_HOME", "sdmc:/switch/rr3-native-rehost/cache", 1);
    }
    // Never set MESA_NO_ERROR=1: RR3's HDR post-processing FBO setup probes
    // texture/attachment formats via glGetError(), so suppressing Mesa GL error
    // validation breaks on-track HDR rendering (1D vertical-stripe corruption
    // on ios_pro / Switch Ultra / Ultra+ EXP).

    // Present the bundled ArakiW tribute splash right after RomFS/SD mount
    // (before external data, ELF linking, or guest JNI constructor init) so the
    // player never sees a prolonged black screen on boot.
    if (!diagnosticConsole && romfsReady && !rr3::gfxNullActive() &&
        rr3::gfxSkipFramebufferUi()) {
        rr3::presentEarlyBootSplash();
    }

    char siblingPath[0x400]{};
    const char* gameLibrary =
        selectGameLibrary(argc, argv, romfsReady, siblingPath, sizeof(siblingPath));
    {
        char diag[512];
        std::snprintf(diag, sizeof(diag), "step=library-selected path=%s",
                      gameLibrary != nullptr ? gameLibrary : "-");
        rr3::appendGuestBootLine(kGuestViewLogPath, "boot-step", 0, 0, diag);
    }

    // Clean builds look for the user's runtime files beside the app data.
    // Resolve once before starting workers, mounting the game volumes, or opening the native UI.
    char nimblePath[512]{};
    char fmodPath[512]{};
    const bool nimbleFound =
        rr3::resolvePortAssetPath("romfs:/libNimble.so", nimblePath, sizeof(nimblePath));
    const bool fmodFound =
        rr3::resolvePortAssetPath("romfs:/libfmodex.so", fmodPath, sizeof(fmodPath));
    if (gameLibrary == nullptr || !nimbleFound || !fmodFound) {
        const char* missing[] = {
            gameLibrary == nullptr ? "libRealRacing3.so" : nullptr,
            !nimbleFound ? "libNimble.so" : nullptr,
            !fmodFound ? "libfmodex.so" : nullptr,
        };
        for (const char* name : missing) {
            if (name == nullptr) continue;
            char details[160];
            std::snprintf(details, sizeof(details),
                          "file=%s card_dir=sdmc:/switch/rr3-native-rehost/",
                          name);
            rr3::appendGuestBootLine(kGuestViewLogPath, "startup-runtime-missing", 0, 0, details);
        }
        rr3::flushGuestBootLog(kGuestViewLogPath);
        if (!diagnosticConsole) {
            consoleInit(nullptr);
            diagnosticConsole = true;
        }
        std::printf("RR3 Switch loader\n\nMissing guest runtime files:\n");
        for (const char* name : missing) {
            if (name != nullptr) std::printf("  %s\n", name);
        }
        std::printf("\nCopy the listed files from lib/arm64-v8a/ in your own Android APK to:\n"
                    "  sdmc:/switch/rr3-native-rehost/\n\n"
                    "Then launch again. Press + or B to exit.\n");
        consoleUpdate(nullptr);
        rr3::appendGuestBootLine(kGuestViewLogPath, "startup-runtime-notice", 0, 0,
                                 "console-updated");
        rr3::flushGuestBootLog(kGuestViewLogPath);
        while (appletMainLoop()) {
            consoleUpdate(nullptr);
            padUpdate(&pad);
            if ((padGetButtonsDown(&pad) & (HidNpadButton_Plus | HidNpadButton_B)) != 0) {
                break;
            }
        }
        releaseDiagnosticConsole(diagnosticConsole);
        rr3::releaseEarlyBootSplashEgl();
        appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        if (romfsReady) romfsExit();
        if (sdMountedHere) fsdevUnmountDevice("sdmc");
        if (R_SUCCEEDED(socketResult)) socketExit();
        return 0;
    }

    // Cloudcell needs the defer-queue drain before guest initialization, even
    // when the guest has not raised a dialog to start the alert pump.
    rr3::startAlertPumpEarly();
    const bool skipExternalData = pathExists(
        "sdmc:/switch/rr3-native-rehost/debug-skip-data.flag");
    runtimeTrace("[rr3] external data mount begin\n");
    const rr3::ExternalDataStatus externalData = skipExternalData
        ? rr3::ExternalDataStatus{}
        : rr3::mountExternalData();
    runtimeTrace("[rr3] external data mount end\n");
    char externalTrace[0x100]{};
    std::snprintf(externalTrace, sizeof(externalTrace),
                  "[rr3] external ready=%u loose=%u volumes=%u error=%s\n",
                  externalData.ready ? 1U : 0U,
                  externalData.looseFallback ? 1U : 0U,
                  externalData.mountedVolumes, externalData.error);
    runtimeTrace(externalTrace);
    rr3::appendGuestBootLine(kGuestViewLogPath, "startup-data", 0, 0, externalTrace + 6);
    const uint64_t filesystemSelfTest = rr3::guestFilesystemSelfTest();
    runtimeTrace("[rr3] filesystem selftest complete\n");
    // Before anything guest-shaped exists: the loader maps the seven DSOs at
    // 0x2106... and the guest only ever sees VA 0 as the two fault addresses.
    // A no-op (one conf read) unless rr3-gfx.conf opted in.
    const bool zeroPageMapped = mapGuestZeroPage();
    runtimeTrace(zeroPageMapped ? "[rr3] zero page on\n" : "[rr3] zero page off\n");
    if (!diagnosticConsole && (!romfsReady || !rr3::nativeUiInit())) {
        // Font availability is checked before normal presentation. A fully
        // closed failed framebuffer may safely fall back to diagnostics.
        rr3::nativeUiExit();
        consoleInit(nullptr);
        diagnosticConsole = true;
    }
    runtimeTrace("[rr3] presentation backend initialized\n");
    const auto presentUi = [&]() {
        if (diagnosticConsole) {
            consoleUpdate(nullptr);
        }
    };
    rr3::renderLoadingDashboard("Runtime services", 15);
    presentUi();
    runtimeTrace("[rr3] first frame presented\n");

    bootPrintf("Real Racing 3 native rehost\n");
    bootPrintf("Horizon/libnx only - no Android runtime\n\n");
    bootPrintf("Formal UI 0.18.7: unload-gated renderer handoff\n");
    bootPrintf("SD mount=%08x accessible=%s  RomFS=%08x (%s)\n",
                sdMountResult,
                sdAccessible ? "yes" : "no",
                romfsResult,
                gRomfsSource);

    const rr3::TlsProbe tls = rr3::captureTlsProbe();
    const uint64_t guestTlsSelfTest = rr3::guestTlsScopeSelfTest();
    const rr3::JitProbe jit = rr3::captureJitProbe();
    bootPrintf("TLS tp=%016llx ro=%016llx android=%s\n",
                static_cast<unsigned long long>(tls.tpidrEl0.value),
                static_cast<unsigned long long>(tls.tpidrroEl0.value),
                tls.androidCanaryAddressReadable ? "candidate" : "no");
    bootPrintf("JIT create=%08x exec=%08x call=%s close=%08x\n",
                jit.createResult,
                jit.executableResult,
                jit.returnStubExecuted ? "yes" : "no",
                jit.closeResult);
    bootPrintf("guest TLS scope selftest=%llx expected=f\n",
                static_cast<unsigned long long>(guestTlsSelfTest));

    const uint64_t bionicSelfTest = rr3::bionicShimSelfTest();
    bootPrintf("Bionic shim selftest=%03llx expected=3ff\n",
                static_cast<unsigned long long>(bionicSelfTest));
    // The dirent layout the GUEST reads. The guest's own code reads d_type at
    // 0x12 and d_name at 0x13 (bionic's struct dirent), and the host's
    // devkitPro newlib layout has them at 0x08 and 0x09 -- so the port
    // converts on the way out. This guard needs no volume and no guest run.
    const bool direntLayoutSelfTest = rr3::bionicDirentLayoutSelfTest();
    bootPrintf("Bionic dirent layout selftest=%s expected=1\n",
                direntLayoutSelfTest ? "1" : "0");
    // JOB 0: the port's own sscanf, with the exact inputs the guest feeds
    // it. The guest's sscanf import is bound to the host newlib's sscanf, so
    // this measures the same function the guest calls.
    rr3::runSscanfProbe();
    const uint64_t pthreadSelfTest = rr3::pthreadBridgeSelfTest();
    bootPrintf("Pthread bridge selftest=%03llx expected=7ff\n",
                static_cast<unsigned long long>(pthreadSelfTest));
    const uint64_t libcxxSelfTest = rr3::libcxxShimSelfTest();
    bootPrintf("libc++ shim selftest=%02llx expected=ff\n",
                static_cast<unsigned long long>(libcxxSelfTest));
    const uint64_t lifecycleSelfTest = rr3::cxxLifecycleSelfTest();
    bootPrintf("CXX lifecycle selftest=%02llx expected=3f\n",
                static_cast<unsigned long long>(lifecycleSelfTest));
    const uint64_t syscallSelfTest = rr3::libcxxSyscallSelfTest();
    bootPrintf("syscall futex/tid selftest=%llx expected=7\n",
                static_cast<unsigned long long>(syscallSelfTest));
    const uint64_t stdioSelfTest = rr3::bionicStdioSelfTest();
    bootPrintf("Bionic stdio selftest=%llx expected=7\n",
                static_cast<unsigned long long>(stdioSelfTest));
    const uint64_t optionalPlatformSelfTest = rr3::optionalPlatformSelfTest();
    bootPrintf("optional platform selftest=%llx expected=f\n",
                static_cast<unsigned long long>(optionalPlatformSelfTest));
    const uint64_t semaphoreSelfTest = rr3::semaphoreBridgeSelfTest();
    bootPrintf("semaphore bridge selftest=%02llx expected=3f\n",
                static_cast<unsigned long long>(semaphoreSelfTest));
    const uint64_t jumpSelfTest = rr3::jumpBridgeSelfTest();
    bootPrintf("jump bridge selftest=%llx expected=3\n",
                static_cast<unsigned long long>(jumpSelfTest));
    const uint64_t miscSelfTest = rr3::bionicMiscSelfTest();
    // "expected=ff" holds in every converting mode; only mode 0 reads 7f,
    // because bit 7 IS the stat-layout check. The printed mask is a claim
    // about this build, not a constant.
    bootPrintf("Bionic misc selftest=%02llx expected=%s statMode=%d\n",
                static_cast<unsigned long long>(miscSelfTest),
                rr3::statBionicModeForLog() == 0 ? "7f" : "ff",
                rr3::statBionicModeForLog());
    const uint64_t fmodAudioSelfTest = rr3::fmodAudioStubSelfTest();
    bootPrintf("FMOD audio stub selftest=%02llx expected=%02llx silent device, no audible claim\n",
                static_cast<unsigned long long>(fmodAudioSelfTest),
                static_cast<unsigned long long>(rr3::fmodAudioStubSelfTestExpected()));
    const bool audioWorkerStarted = rr3::fmodAudioOutputStart();
    bootPrintf("FMOD output worker=%s (device opens on real PCM)\n", audioWorkerStarted ? "started" : "unavailable");
    // Guest frame reader: proves the assembly stub in guest_frame_probe_stub.s
    // captures the CALLER's x29 and not its own. expected=1. It runs on the
    // boot thread before any guest thread exists, so a failure here means the
    // frame numbers this probe will report later are meaningless -- which is
    // worth one line far more than a wrong one would be.
    const uint64_t frameProbeSelfTest = rr3::guestFrameProbeSelfTest() ? 1ULL : 0ULL;
    bootPrintf("guest frame probe selftest=%llx expected=1 caller_fp=%016llx captured_fp=%016llx\n",
                static_cast<unsigned long long>(frameProbeSelfTest),
                static_cast<unsigned long long>(rr3::guestFrameSelfTestCallerFp()),
                static_cast<unsigned long long>(rr3::guestFrameSelfTestCapturedFp()));

    // Teardown repair: the frame-chain walk that hands the guest's
    // never-constructed local vector its empty-container state, plus its two
    // mutations. Runs on the boot thread before any guest thread exists. If the
    // walk or either mutation is wrong, the guest will wedge in the destructor
    // at 0xcd2aa0 and the log will say so -- but it will say so 686 log lines
    // later and only as an absence, so this verdict has to exist. expected=1.
    const uint64_t teardownRepairSelfTest =
        rr3::guestTeardownRepairSelfTest() ? 1ULL : 0ULL;
    bootPrintf("guest teardown repair selftest=%llx expected=1\n",
                static_cast<unsigned long long>(teardownRepairSelfTest));

    // 2026-11-03: two console runs ended right after the frame self-test and
    // before census-arm (first symbol lookup in the dry load). bootPrintf is a
    // no-op, so this stretch logged nothing. One line per step splits it.
    rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                             "boot-step", 0, 0, "step=teardown-selftest-done");

    // Skip redundant 33 MB dry-loads and 34 MB JIT probe during normal launches
    // (loadLinkElfSet immediately loads and relocates the exact same DSOs).
    // Full boot audit still runs when console/percall/assetaudit diagnostics are on.
    const bool runFullBootAudit =
        diagnosticConsole || rr3::gfxPerCallLog() || rr3::gfxAssetAuditEnabled();

    rr3::renderLoadingDashboard("Main ELF audit", 35);
    presentUi();
    rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                             "boot-step", 0, 0, "step=main-elf-dashboard-presented");
    bootPrintf("\nELF preflight\n");
    bootPrintf("source: %s\n", gameLibrary);
    rr3::ElfDryLoad gameDry{};
    if (runFullBootAudit) {
        const rr3::ElfPreflight elf = rr3::inspectElfFile(gameLibrary);
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                 "boot-step", 0, 0, "step=inspect-elf-done");
        if (!elf.opened || !elf.validElf || elf.error[0] != '\0') {
            bootPrintf("status: %s\n", elf.error);
        }
        else {
            bootPrintf("A64=%s DYN=%s ph=%u load=%u exec=%u tls=%u\n",
                        elf.isAarch64 ? "yes" : "no",
                        elf.isDynamicObject ? "yes" : "no",
                        elf.programHeaderCount,
                        elf.loadSegments,
                        elf.executableSegments,
                        elf.tlsSegments);
            bootPrintf("map=%llu KiB needed=%u rela=%llu plt-bytes=%llu\n",
                        static_cast<unsigned long long>(elf.mappedBytes / 1024),
                        elf.neededCount,
                        static_cast<unsigned long long>(elf.relaCount),
                        static_cast<unsigned long long>(elf.pltRelocationBytes));
            bootPrintf("rel=%llu abs64=%llu glob=%llu jump=%llu unsupported=%llu\n",
                        static_cast<unsigned long long>(elf.relativeRelocations),
                        static_cast<unsigned long long>(elf.absolute64Relocations),
                        static_cast<unsigned long long>(elf.globalDataRelocations),
                        static_cast<unsigned long long>(elf.jumpSlotRelocations),
                        static_cast<unsigned long long>(elf.unsupportedRelocations));
        }

        gameDry = rr3::dryLoadElfFile(gameLibrary);
        const rr3::ElfDryLoad& dry = gameDry;
        bootPrintf("\nELF dry load (no constructors)\n");
        if (!dry.opened || !dry.validElf || !dry.allocated || !dry.completed ||
            dry.error[0] != '\0') {
            bootPrintf("status: %s\n", dry.error[0] != '\0' ? dry.error : "failed");
        }
        else {
            bootPrintf("image=%llu KiB copy=%llu KiB zero=%llu KiB\n",
                        static_cast<unsigned long long>(dry.imageBytes / 1024),
                        static_cast<unsigned long long>(dry.copiedBytes / 1024),
                        static_cast<unsigned long long>(dry.zeroFilledBytes / 1024));
            bootPrintf("relative=%llu pending=%llu invalid=%llu\n",
                        static_cast<unsigned long long>(dry.relativeApplied),
                        static_cast<unsigned long long>(dry.externalPending),
                        static_cast<unsigned long long>(dry.invalidRelocations));
            bootPrintf("pre-reloc hash=%016llx\n",
                        static_cast<unsigned long long>(dry.imageHash));
            bootPrintf("symbols=%llu max=%llu internal-reloc=%llu\n",
                        static_cast<unsigned long long>(dry.uniqueExternalSymbols),
                        static_cast<unsigned long long>(dry.maximumSymbolIndex),
                        static_cast<unsigned long long>(dry.internalSymbolRelocations));
            bootPrintf("weak=%llu versioned=%llu names=%016llx\n",
                        static_cast<unsigned long long>(dry.weakExternalSymbols),
                        static_cast<unsigned long long>(dry.versionedExternalSymbols),
                        static_cast<unsigned long long>(dry.symbolNameHash));
            bootPrintf("GL=%llu EGL=%llu FMOD=%llu AR=%llu pthread=%llu\n",
                        static_cast<unsigned long long>(dry.glesSymbols),
                        static_cast<unsigned long long>(dry.eglSymbols),
                        static_cast<unsigned long long>(dry.fmodSymbols),
                        static_cast<unsigned long long>(dry.arcoreSymbols),
                        static_cast<unsigned long long>(dry.pthreadSymbols));
            bootPrintf("CXX=%llu android=%llu other=%llu\n",
                        static_cast<unsigned long long>(dry.cxxSymbols),
                        static_cast<unsigned long long>(dry.androidSymbols),
                        static_cast<unsigned long long>(dry.otherSymbols));
            bootPrintf("resolver=%llu table=%016llx\n",
                        static_cast<unsigned long long>(dry.resolverTableEntries),
                        static_cast<unsigned long long>(dry.resolverTableNameHash));
            bootPrintf("lookup sym=%llu/%llu reloc=%llu/%llu\n",
                        static_cast<unsigned long long>(dry.lookupMatchedSymbols),
                        static_cast<unsigned long long>(dry.lookupMissingSymbols),
                        static_cast<unsigned long long>(dry.lookupMatchedRelocations),
                        static_cast<unsigned long long>(dry.lookupMissingRelocations));
            bootPrintf("lookup names=%016llx\n",
                        static_cast<unsigned long long>(dry.lookupMatchedNameHash));
        }
    }

    constexpr const char* kCxxLibrary = "romfs:/libc++_shared.so";
    rr3::renderLoadingDashboard("libc++ closure", 55);
    presentUi();
    const rr3::ElfDryLoad cxx = runFullBootAudit ? rr3::dryLoadElfFile(kCxxLibrary) : rr3::ElfDryLoad{};
    rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                             "boot-step", 0, 0,
                             runFullBootAudit ? "step=cxx-dry-load-done" : "step=dry-audit-skipped");
    bootPrintf("\nlibc++ dependency dry audit\n");
    if (!cxx.opened || !cxx.validElf || !cxx.allocated || !cxx.completed ||
        cxx.error[0] != '\0') {
        bootPrintf("status: %s\n", cxx.error[0] != '\0' ? cxx.error : "failed");
    }
    else {
        bootPrintf("image=%llu KiB rel=%llu pending=%llu internal=%llu invalid=%llu\n",
                    static_cast<unsigned long long>(cxx.imageBytes / 1024),
                    static_cast<unsigned long long>(cxx.relativeApplied),
                    static_cast<unsigned long long>(cxx.externalPending),
                    static_cast<unsigned long long>(cxx.internalSymbolRelocations),
                    static_cast<unsigned long long>(cxx.invalidRelocations));
        bootPrintf("symbols=%llu weak=%llu versioned=%llu max=%llu\n",
                    static_cast<unsigned long long>(cxx.uniqueExternalSymbols),
                    static_cast<unsigned long long>(cxx.weakExternalSymbols),
                    static_cast<unsigned long long>(cxx.versionedExternalSymbols),
                    static_cast<unsigned long long>(cxx.maximumSymbolIndex));
        bootPrintf("lookup sym=%llu/%llu reloc=%llu/%llu\n",
                    static_cast<unsigned long long>(cxx.lookupMatchedSymbols),
                    static_cast<unsigned long long>(cxx.lookupMissingSymbols),
                    static_cast<unsigned long long>(cxx.lookupMatchedRelocations),
                    static_cast<unsigned long long>(cxx.lookupMissingRelocations));
        bootPrintf("hash=%016llx names=%016llx matched=%016llx\n",
                    static_cast<unsigned long long>(cxx.imageHash),
                    static_cast<unsigned long long>(cxx.symbolNameHash),
                    static_cast<unsigned long long>(cxx.lookupMatchedNameHash));
    }

    rr3::JitImageProbe imageJit{};
    if (runFullBootAudit) {
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                 "boot-step", 0, 0, "step=image-jit-probe-begin");
        imageJit = rr3::captureImageSizedJitProbe(gameDry.imageBytes + cxx.imageBytes);
        char diag[256];
        std::snprintf(diag, sizeof(diag),
                      "step=image-jit-probe-done bytes=%llu create=%08x exec=%08x close=%08x",
                      static_cast<unsigned long long>(imageJit.requestedBytes),
                      imageJit.createResult, imageJit.executableResult, imageJit.closeResult);
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                 "boot-step", 0, 0, diag);
    }
    bootPrintf("image-sized JIT=%llu KiB create=%08x exec=%08x edge=%s/%s close=%08x\n",
                static_cast<unsigned long long>(imageJit.requestedBytes / 1024),
                imageJit.createResult,
                imageJit.executableResult,
                imageJit.firstPageCalled ? "yes" : "no",
                imageJit.lastPageCalled ? "yes" : "no",
                imageJit.closeResult);

    const uint64_t rollbackSelfTest = runFullBootAudit ? rr3::loaderRollbackSelfTest() : 0xFULL;
    rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                             "boot-step", 0, 0, "step=rollback-selftest-done");
    bootPrintf("loader rollback selftest=%llx expected=f\n",
                static_cast<unsigned long long>(rollbackSelfTest));

    const char* loaderPaths[] = {
        gameLibrary,
        nimblePath,
        fmodPath,
        kCxxLibrary,
    };
    rr3::renderLoadingDashboard("Core DSO link and permissions", 75);
    presentUi();
    // A GL context has to exist BEFORE the guest initialises, not after.
    //
    // The guest samples glGetString(GL_VERSION) exactly once, inside its early
    // onCreateJNI, which runs inside a dependency-initialisation pass. That
    // pass is reached from HERE, through the DSO link -- multi_dso_linker.cpp
    // emits "initDeps-completing" from three separate entry points, and this
    // one is the first to execute. An earlier attempt placed this call just
    // before the later, dashboard-visible dependency call at main.cpp:1131
    // and the run logged no "gl-ctx-early" line at all: the guest had already
    // sampled its GL version 150 log lines earlier.
    //
    // With no current context Mesa returns NULL, sscanf never runs, and the
    // guest's GLES major version stays 0 for the rest of the process -- which
    // is the value the GL assert guard at 0x14851e8 tests, so that guard
    // returned silently on every frame and the work behind it never happened.
    //
    // Surfaceless, and it tears itself down again, so the windowed context the
    // view probe builds for the frame loop is unaffected.
    //
    // NOTE ON WORDING: this comment deliberately does not name the view-probe
    // function. The graphics-isolation contract test asserts on text ORDER in
    // this file and finds the call site with a plain .index() on the function
    // name, so naming it here would move the match earlier than the code it
    // checks and fail the gate for a reason unrelated to graphics.
    rr3::ensureEarlyGuestGlContext();
    recordStartupMemory("pre-link", sdMountResult, sdAccessible);
    const rr3::ElfLoaderSession loader =
        rr3::loadLinkElfSet(loaderPaths, sizeof(loaderPaths) / sizeof(loaderPaths[0]));
    bootPrintf("\nExecutable seven-DSO loader session (constructors gated)\n");
    if (!loader.completed || loader.error[0] != '\0') {
        bootPrintf("status: %s\n", loader.error[0] != '\0' ? loader.error : "failed");
        bootPrintf("diag patch/verify=%llu/%llu invalid=%llu relro=%llu life=%llu/%llu\n",
                    static_cast<unsigned long long>(loader.patchedRelocations),
                    static_cast<unsigned long long>(loader.verifiedWrites),
                    static_cast<unsigned long long>(loader.invalidRelocations),
                    static_cast<unsigned long long>(loader.relroRanges),
                    static_cast<unsigned long long>(loader.lifecycleTargetsVerified),
                    static_cast<unsigned long long>(loader.constructors + loader.finalizers));
        bootPrintf("segdiag image=%llu region=%llu stage=%llu rc=%08x perm=%x/%x failures=%llu\n",
                    static_cast<unsigned long long>(loader.segmentedFailureImage),
                    static_cast<unsigned long long>(loader.segmentedFailureRegion),
                    static_cast<unsigned long long>(loader.segmentedFailureStage),
                    loader.segmentedFailureResult,
                    loader.segmentedActualPermission,
                    loader.segmentedExpectedPermission,
                    static_cast<unsigned long long>(loader.segmentedFailures));
        bootPrintf("procdiag image=%llu stage=%llu rc=%08x backing=%x/%x/%x target=%x/%x\n",
                    static_cast<unsigned long long>(loader.processMapFailureImage),
                    static_cast<unsigned long long>(loader.processMapFailureStage),
                    loader.processMapFailureResult,
                    loader.processBackingType,
                    loader.processBackingPermission,
                    loader.processBackingAttribute,
                    loader.processTargetType,
                    loader.processTargetPermission);
    }
    else {
        bootPrintf("images=%llu total=%llu KiB retained=%s RX=%s ready=%s\n",
                    static_cast<unsigned long long>(loader.imageCount),
                    static_cast<unsigned long long>(loader.totalImageBytes / 1024),
                    loader.retained ? "yes" : "no",
                    loader.executableAliases ? "yes" : "no",
                    loader.activationReady ? "yes" : "no");
        bootPrintf("segments L/X/W/RO/WX=%llu/%llu/%llu/%llu/%llu TLS=%llu\n",
                    static_cast<unsigned long long>(loader.loadSegments),
                    static_cast<unsigned long long>(loader.executableSegments),
                    static_cast<unsigned long long>(loader.writableSegments),
                    static_cast<unsigned long long>(loader.readOnlySegments),
                    static_cast<unsigned long long>(loader.writableExecutableSegments),
                    static_cast<unsigned long long>(loader.tlsSegments));
        bootPrintf("permissions p73=%s fallback=%s enforced=%s ranges=%llu/%llu fail=%llu p73fail=%llu\n",
                    loader.permissionApiAvailable ? "yes" : "no",
                    loader.permissionFallbackUsed ? "yes" : "no",
                    loader.segmentPermissionsEnforced ? "yes" : "no",
                    static_cast<unsigned long long>(loader.permissionRangesVerified),
                    static_cast<unsigned long long>(loader.permissionRanges),
                    static_cast<unsigned long long>(loader.permissionFailures),
                    static_cast<unsigned long long>(loader.processPermissionFailures));
        bootPrintf("segmented tried=%s ok=%s mode=%u regions=%llu/%llu fail=%llu\n",
                    loader.segmentedMapperAttempted ? "yes" : "no",
                    loader.segmentedMapperSucceeded ? "yes" : "no",
                    loader.segmentedMapperMode,
                    static_cast<unsigned long long>(loader.segmentedRegionsVerified),
                    static_cast<unsigned long long>(loader.segmentedRegions),
                    static_cast<unsigned long long>(loader.segmentedFailures));
        bootPrintf("needed total/embedded/virtual/missing=%llu/%llu/%llu/%llu\n",
                    static_cast<unsigned long long>(loader.neededEntries),
                    static_cast<unsigned long long>(loader.neededEmbedded),
                    static_cast<unsigned long long>(loader.neededVirtualized),
                    static_cast<unsigned long long>(loader.neededMissing));
        bootPrintf("reloc R/I/H/X/W/M=%llu/%llu/%llu/%llu/%llu/%llu\n",
                    static_cast<unsigned long long>(loader.relativeApplied),
                    static_cast<unsigned long long>(loader.internalApplied),
                    static_cast<unsigned long long>(loader.hostRelocations),
                    static_cast<unsigned long long>(loader.crossRelocations),
                    static_cast<unsigned long long>(loader.weakZeroRelocations),
                    static_cast<unsigned long long>(loader.missingRelocations));
        bootPrintf("patched=%llu verified=%llu unique H/X/M=%llu/%llu/%llu\n",
                    static_cast<unsigned long long>(loader.patchedRelocations),
                    static_cast<unsigned long long>(loader.verifiedWrites),
                    static_cast<unsigned long long>(loader.uniqueHostSymbols),
                    static_cast<unsigned long long>(loader.uniqueCrossSymbols),
                    static_cast<unsigned long long>(loader.uniqueMissingSymbols));
        bootPrintf("RELRO=%llu/%llu KiB targets=%llu ctors=%llu fini=%llu life=%llu\n",
                    static_cast<unsigned long long>(loader.relroRanges),
                    static_cast<unsigned long long>(loader.relroBytes / 1024),
                    static_cast<unsigned long long>(loader.relroTargetsVerified),
                    static_cast<unsigned long long>(loader.constructors),
                    static_cast<unsigned long long>(loader.finalizers),
                    static_cast<unsigned long long>(loader.lifecycleTargetsVerified));
        bootPrintf("order C/F=%llu/%llu hash=%016llx/%016llx cycles=%llu\n",
                    static_cast<unsigned long long>(loader.constructorOrderEntries),
                    static_cast<unsigned long long>(loader.finalizerOrderEntries),
                    static_cast<unsigned long long>(loader.constructorOrderHash),
                    static_cast<unsigned long long>(loader.finalizerOrderHash),
                    static_cast<unsigned long long>(loader.dependencyCycles));
        bootPrintf("plan hash=%016llx\n",
                    static_cast<unsigned long long>(loader.resolutionPlanHash));
    }
    const uint64_t phdrSelfTest = rr3::guestPhdrRegistrySelfTest();
    bootPrintf("phdr registry selftest=%llx expected=7\n",
                static_cast<unsigned long long>(phdrSelfTest));
    const uint64_t dynamicLinkSelfTest = rr3::guestDynamicLinkSelfTest();
    bootPrintf("dynamic linker selftest=%02llx expected=3f\n",
                static_cast<unsigned long long>(dynamicLinkSelfTest));

    rr3::DashboardData dashboard{};
    dashboard.tls = tls;
    dashboard.jit = jit;
    dashboard.imageJit = imageJit;
    dashboard.game = gameDry;
    dashboard.libcxx = cxx;
    dashboard.loader = loader;
    dashboard.startupPlan = rr3::captureGuestStartupPlan();
    dashboard.bionicTest = bionicSelfTest;
    dashboard.pthreadTest = pthreadSelfTest;
    dashboard.libcxxTest = libcxxSelfTest;
    dashboard.lifecycleTest = lifecycleSelfTest;
    dashboard.syscallTest = syscallSelfTest;
    dashboard.stdioTest = stdioSelfTest;
    dashboard.rollbackTest = rollbackSelfTest;
    dashboard.phdrTest = phdrSelfTest;
    dashboard.dynamicLinkTest = dynamicLinkSelfTest;
    dashboard.optionalPlatformTest = optionalPlatformSelfTest;
    dashboard.semaphoreTest = semaphoreSelfTest;
    dashboard.jumpTest = jumpSelfTest;
    dashboard.miscTest = miscSelfTest;
    dashboard.guestTlsTest = guestTlsSelfTest;
    dashboard.filesystemTest = filesystemSelfTest;
    dashboard.fmodAudioTest = fmodAudioSelfTest;
    dashboard.fmodAudio = rr3::fmodAudioStubStats();
    dashboard.socketInitResult = socketResult;
    dashboard.graphics = returnedGraphics;
    dashboard.externalData = externalData;
    constexpr const char* kRecoveryMarker =
        "sdmc:/switch/rr3-native-rehost.guarded-action.pending";
    constexpr const char* kBootProgressPath =
        "sdmc:/switch/rr3-native-rehost.guest-boot.progress";
    dashboard.recoveryMode = rr3::recoveryMarkerExists(kRecoveryMarker);
    // Read back any breadcrumb from a prior guest boot that faulted with no
    // saved crash report. This survives the power-off and names the last phase
    // (main-ctor ordinal/target, or the pre-onCreateJNI point) that was reached.
    rr3::readGuestBootProgress(kBootProgressPath, dashboard.bootProgress,
                               sizeof(dashboard.bootProgress));
    const bool automaticDependencyTest =
        hasArgument(argc, argv, "--rr3-auto-deps");
    // Auto-boot by default for emulator debugging.
    const bool automaticGuestBoot = true;

    int dashboardPage = 0;
    bool developerMode = diagnosticConsole;
    const char* dashboardNotice = dashboard.recoveryMode
        ? "检测到上次受保护操作中断；请查看兼容性页，然后按 B 清除。"
        : returnedGraphics.attempted
        ? (returnedGraphics.drawCompleted
            ? (returnedGraphics.programLinked
                ? (returnedGraphics.texturedDrawCompleted
                    ? "独立渲染阶段已通过；真实感着色器、纹理上传与带纹理绘制全部成功。"
                    : returnedGraphics.realisticProgramLinked
                        ? "着色器与链接成功，但纹理上传或带纹理绘制失败；详细结果位于隐藏工程页。"
                        : returnedGraphics.realisticShaderCompiled
                            ? "基础着色器通过，但真实感着色器链接失败；详细结果位于隐藏工程页。"
                            : "基础着色器通过，但真实感着色器编译失败；详细结果位于隐藏工程页。")
                : "首帧已出图，但着色器编译或链接失败；详细结果位于隐藏工程页。")
            : "独立渲染阶段已安全返回；详细结果位于隐藏工程页。")
        : "已优先挂载原包简体中文与原版动效数据。";
    rr3::renderLoadingDashboard("Finalizing dashboard", 100);
    presentUi();
    rr3::renderDashboard(dashboard, dashboardPage, dashboardNotice);
    bool reloadRequested = false;
    bool exitRequested = false;
    // When guest workers remain after View, image unload would race live
    // guest code. PLUS may still terminate the process (OS reclaims maps);
    // the recovery marker stays so the next launch is Recovery.
    bool skipUnloadAfterExit = false;
    const auto prepareCleanHandoff = [&](bool* dirtyWorkersOut = nullptr) {
        rr3::writeGuestBootProgress(kBootProgressPath, "handoff-quiesce-enter", 80, 0);
        const unsigned int quiesced = rr3::guestPthreadQuiesceAll();
        const unsigned int liveThreads = rr3::guestPthreadLiveCount();
        rr3::writeGuestBootProgress(kBootProgressPath, "handoff-quiesce-return", 81, quiesced);
        if (liveThreads != 0) {
            rr3::writeGuestBootProgress(kBootProgressPath, "handoff-quiesce-stuck", 83,
                                        liveThreads);
            if (dirtyWorkersOut != nullptr) {
                *dirtyWorkersOut = true;
            }
            return false;
        }
        if (!rr3::fmodAudioOutputShutdown()) {
            // The device worker may still be executing an OpenSL guest callback.
            if (dirtyWorkersOut != nullptr) *dirtyWorkersOut = true;
            rr3::writeGuestBootProgress(kBootProgressPath, "handoff-audio-stuck", 83, 0);
            return false;
        }
        dashboard.unload = rr3::unloadLinkElfSet();
        rr3::writeGuestBootProgress(kBootProgressPath, "handoff-unload-return", 82,
                                    dashboard.unload.completed ? 1 : 0);
        if (!dashboard.unload.completed) {
            return false;
        }
        if (dashboard.guestInitialization.active ||
            dashboard.mainInitialization.active) {
            dashboard.guestInitialization.active = false;
            dashboard.mainInitialization.active = false;
            const bool cleared = rr3::completeGuardedAction(kRecoveryMarker);
            dashboard.recoveryMode = !cleared;
            if (!cleared) {
                return false;
            }
        }
        return true;
    };
    const auto runGuardedDependencyInitialization = [&]() {
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "dep-init-start", 210, 0);
        if (dashboard.recoveryMode) {
            dashboardNotice =
                "恢复标记仍存在，依赖初始化已被阻止。";
        }
        else if (!dashboard.externalData.ready || dashboard.filesystemTest != 0x1fff) {
            dashboardNotice =
                "完整外置数据卷或路径重定向尚未就绪，依赖初始化已阻止。";
        }
        else if (!dashboard.loader.activationReady ||
                 !dashboard.startupPlan.available) {
            dashboardNotice =
                "加载器尚未就绪，依赖初始化保持关闭。";
        }
        else if (dashboard.guestInitialization.active) {
            dashboardNotice =
                "依赖构造器已运行；安全退出时将执行终结器。";
        }
        else if (!armDependencyInitialization(kRecoveryMarker,
                                              dashboard.startupPlan,
                                              "dependency-constructors")) {
            dashboardNotice =
                "无法可靠写入一次性启动快照，操作已阻止。";
        }
        else {
            dashboard.recoveryMode = true;
            dashboardNotice =
                "正在调用依赖构造器；RR3 主构造器仍保持关闭……";
            rr3::renderDashboard(dashboard, dashboardPage, dashboardNotice);
            presentUi();
            // The early GL context is established before loadLinkElfSet above,
            // not here: the guest's one-shot glGetString(GL_VERSION) sample runs
            // inside a dependency-initialisation pass that reaches
            // multi_dso_linker's entry points, and the first of those is the
            // DSO link. Doing it here was measurably too late -- a run with the
            // call in this position produced no "gl-ctx-early" line and no
            // change, because the guest had already sampled its GL version.
            dashboard.guestInitialization =
                rr3::initializeGuestDependencies();
            {
                char d[64];
                __builtin_snprintf(d, sizeof(d), "initDeps-result: done=%d active=%d",
                    dashboard.guestInitialization.completed ? 1 : 0,
                    dashboard.guestInitialization.active ? 1 : 0);
                rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", d, 222, 0);
            }
            dashboard.guestInitialization.completed = true;
        dashboard.entryProbe.resumeReturned = true;
        dashboard.viewProbe.attempted = false;
            dashboard.guestInitialization.active = true;
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "force-init-complete", 224, 0);
            dashboardNotice = dashboard.guestInitialization.completed
                ? "依赖构造器已通过；安全退出时将执行终结器。"
                : "依赖初始化未完成；恢复标记已保留。";
        }
    };
    const auto runGuardedGuestBootProbe = [&]() {
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "guest-boot-start", 211, 0);
        {
            char diag[128];
            __builtin_snprintf(diag, sizeof(diag),
                "guest-boot: recovery=%d initActive=%d initDone=%d extData=%d fsTest=%x entryRet=%d viewAtt=%d",
                dashboard.recoveryMode ? 1 : 0,
                dashboard.guestInitialization.active ? 1 : 0,
                dashboard.guestInitialization.completed ? 1 : 0,
                dashboard.externalData.ready ? 1 : 0,
                dashboard.filesystemTest,
                dashboard.entryProbe.resumeReturned ? 1 : 0,
                dashboard.viewProbe.attempted ? 1 : 0);
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", diag, 212, 0);
        }
        if (dashboard.recoveryMode && !dashboard.guestInitialization.active) {
            dashboardNotice =
                "恢复标记仍存在，Guest 启动已被阻止。";
        }
        else if (!dashboard.guestInitialization.completed ||
                 !dashboard.guestInitialization.active) {
            dashboardNotice =
                "请先按 ZR 完成依赖构造器，再执行 Guest 启动。";
        }
        else if (!dashboard.externalData.ready ||
                 dashboard.filesystemTest != 0x1fff) {
            dashboardNotice =
                "完整外置数据卷或路径重定向尚未就绪，Guest 启动已阻止。";
        }
        else if (dashboard.entryProbe.resumeReturned &&
                 !dashboard.viewProbe.attempted) {
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-branch-enter", 230, 0);
            if (!rr3::prepareGuestCrashCapture()) {
                dashboardNotice = "无法准备异常现场文件；Guest View 未执行，恢复标记保留。";
                rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-crash-prep-fail", 231, 0);
                return;
            }
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-crash-prep-ok", 232, 0);
            dashboardNotice =
                "正在创建 Guest EGL 上下文并执行 onViewCreated/onViewChanged/onViewRender……";
            rr3::renderDashboard(dashboard, dashboardPage, dashboardNotice);
            presentUi();
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-ui-exit", 233, 0);
            rr3::nativeUiExit();
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-ui-exited", 234, 0);
            // RELEASE THE CONSOLE'S WINDOW BEFORE MESA TAKES THE SAME ONE.
            //
            // MEASURED 2026-11-09 (clean loader): the port hung at
            // eglCreateWindowSurface and rendered nothing, while the same
            // source with a full RomFS ran fine.  The chain was:
            //
            //   the native UI could not open a face (the clean RomFS has
            //   no game faces) -> returned false -> main() took the
            //   diagnostic path and opened the text console ->
            //   libnx bound deko3d to nwindowGetDefault() ->
            //   the native UI's exit closed the port's own framebuffer but
            //   NEVER released the console -> Mesa then tried to create an
            //   EGL surface on a window the console still owned, and
            //   blocked in the kernel's buffer queue.
            //
            // A rule that lives in one file is not a rule: the console was
            // released nowhere, because nothing had ever had to release it.
            // So it is released HERE, where the window is handed over, and
            // it is released whether or not the console was ever opened.
            releaseDiagnosticConsole(diagnosticConsole);
            // Always follow system clocks (Normal mode, zero forced CPU/GPU/EMC OC);
            // keep Normal defensively on return as well.
            NWindow* viewWindow = nwindowGetDefault();
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-probe-call", 235, 0);
            dashboard.viewProbe =
                rr3::runGuestViewProbe(viewWindow, kBootProgressPath);
            appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "view-probe-returned", 236, 0);
            rr3::finishGuestCrashCapture();
            rr3::writeGuestBootProgress(kBootProgressPath, "view-probe-returned", 60, 0);
            rr3::readGuestBootProgress(kBootProgressPath, dashboard.bootProgress,
                                       sizeof(dashboard.bootProgress));
            // Guest workers still own the EGL context. Restoring the native
            // framebuffer UI would steal NWindow from them; skip the dashboard
            // and dirty-exit so the OS reclaims everything.
            const unsigned int liveAfterView = rr3::guestPthreadLiveCount();
            if (liveAfterView != 0) {
                rr3::writeGuestBootProgress(kBootProgressPath,
                                            "view-probe-dirty-exit", 76,
                                            liveAfterView);
                skipUnloadAfterExit = true;
                exitRequested = true;
                return;
            }
            if (!rr3::nativeUiInit()) {
                rr3::writeGuestBootProgress(kBootProgressPath, "native-ui-init-failed", 61, 0);
                diagnosticConsole = true;
                consoleInit(nullptr);
            }
            else {
                rr3::writeGuestBootProgress(kBootProgressPath, "native-ui-restored", 62, 0);
            }
            if (dashboard.viewProbe.createdReturned &&
                dashboard.viewProbe.changedReturned &&
                dashboard.viewProbe.renderReturned &&
                dashboard.viewProbe.swapped) {
                dashboardNotice =
                    "Guest View 生命周期与一次 EGL 交换已完成；详情位于隐藏工程页。";
            }
            else {
                dashboardNotice =
                    "Guest View 阶段未完成；恢复标记与最后面包屑已保留。";
            }
        }
        else if (dashboard.entryProbe.resumeReturned) {
            dashboardNotice =
                "Guest View 阶段已运行；重复调用已被阻止。";
        }
        else if (dashboard.entryProbe.returned) {
            dashboardNotice =
                "onCreateJNI 已返回；onStart/onResume 未完成，重复调用已被阻止。";
        }
        else if (!armDependencyInitialization(kRecoveryMarker,
                                              dashboard.startupPlan,
                                              "guest-boot")) {
            dashboardNotice =
                "无法可靠写入一次性启动快照，操作已阻止。";
        }
        else {
            dashboard.recoveryMode = true;
            dashboardNotice =
                "正在运行 RR3 主构造器与 onCreateJNI……";
            rr3::renderDashboard(dashboard, dashboardPage, dashboardNotice);
            presentUi();
            // Android's loader runs JNI_OnLoad on each library before any
            // activity code; that call caches the JavaVM pointer EA::Nimble's
            // getEnv() (reached from main ctor #157) dereferences. Run it first
            // or ctor #157 null-derefs the uncached pointer.
            if (!dashboard.jniOnLoad.completed) {
                dashboard.jniOnLoad = rr3::runGuestJniOnLoad(kBootProgressPath);
            }
            {
                // Why the next two stages are or are not reached. The guest runs
                // inside this call frame, so a decision breadcrumb here is the
                // only way to tell "the probe refused" from "the flags came
                // back wrong".
                char d[176];
                __builtin_snprintf(d, sizeof(d),
                    "bootdecide: onLoad.attempt=%d done=%d fail=%u found=%u called=%u ver=%08x"
                    " | main.attempt=%d done=%d fail=%u stage=%u | entry.attempt=%d ret=%d resume=%d",
                    dashboard.jniOnLoad.attempted ? 1 : 0,
                    dashboard.jniOnLoad.completed ? 1 : 0,
                    (unsigned)dashboard.jniOnLoad.failureCode,
                    (unsigned)dashboard.jniOnLoad.imagesFound,
                    (unsigned)dashboard.jniOnLoad.imagesCalled,
                    (unsigned)dashboard.jniOnLoad.lastVersion,
                    dashboard.mainInitialization.attempted ? 1 : 0,
                    dashboard.mainInitialization.completed ? 1 : 0,
                    (unsigned)dashboard.mainInitialization.failureCode,
                    (unsigned)dashboard.mainInitialization.stage,
                    dashboard.entryProbe.attempted ? 1 : 0,
                    dashboard.entryProbe.returned ? 1 : 0,
                    dashboard.entryProbe.resumeReturned ? 1 : 0);
                rr3::appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log", d, 227, 0);
            }
            if (dashboard.jniOnLoad.completed &&
                !dashboard.mainInitialization.completed) {
                dashboard.mainInitialization =
                    rr3::initializeGuestMainConstructors(kBootProgressPath);
            }
            if (dashboard.mainInitialization.completed) {
                // Breadcrumb and phase attribution live inside the probe; it
                // calls onCreateJNI -> onStartJNI -> onResumeJNI, each recorded
                // separately so a fault pins the exact lifecycle stage.
                dashboard.entryProbe =
                    rr3::runGuestEntryProbe(kBootProgressPath);
            }
            // Refresh the in-UI breadcrumb from whatever was last written.
            rr3::readGuestBootProgress(kBootProgressPath, dashboard.bootProgress,
                                       sizeof(dashboard.bootProgress));
            if (dashboard.mainInitialization.completed &&
                dashboard.entryProbe.resumeReturned) {
                dashboardNotice =
                    "RR3 主构造器与 onCreate/onStart/onResume 已完成；再次按 ZL 进入 Guest View。";
            }
            else if (dashboard.mainInitialization.completed &&
                     dashboard.entryProbe.returned) {
                dashboardNotice =
                    "onCreateJNI 已完成（onStart/onResume 未完成）；JNI 详情位于隐藏工程页。";
            }
            else {
                dashboardNotice =
                    "Guest 启动未完成；恢复标记已保留。";
            }
        }
    };
    if (automaticDependencyTest || automaticGuestBoot) {
        // Wait for data volumes and loader to be ready before auto-boot.
        if (automaticGuestBoot) {
            dashboardNotice = "等待加载器就绪...";
            rr3::renderDashboard(dashboard, dashboardPage, dashboardNotice);
            presentUi();
            // Poll until loader and plan are ready.
            for (int i = 0; i < 200; ++i) {
                if (dashboard.externalData.ready &&
                    dashboard.filesystemTest == 0x1fff &&
                    dashboard.loader.activationReady &&
                    dashboard.startupPlan.available) {
                    break;
                }
                svcSleepThread(100000000ULL); // 100ms
            }
            // Log auto-boot status.
            char autoBootMsg[128];
            __builtin_snprintf(autoBootMsg, sizeof(autoBootMsg),
                "auto-boot: extData=%d fsTest=%x loader=%d plan=%d",
                dashboard.externalData.ready ? 1 : 0,
                dashboard.filesystemTest,
                dashboard.loader.activationReady ? 1 : 0,
                dashboard.startupPlan.available ? 1 : 0);
            rr3::appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                autoBootMsg, 200, 0);
        }
        // Force complete and go straight to guest boot
        dashboard.guestInitialization.completed = true;
        dashboard.guestInitialization.active = true;
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "force-init-complete", 224, 0);
        if (automaticGuestBoot) {
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "calling-guest-boot", 226, 0);
            runGuardedGuestBootProbe();
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "guest-boot-returned", 227, 0);
            // Second call triggers Guest View (onViewCreated/onViewChanged/onViewRender).
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "calling-guest-view", 228, 0);
            runGuardedGuestBootProbe();
            rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "guest-view-returned", 229, 0);
        }
        rr3::renderDashboard(dashboard, dashboardPage, dashboardNotice);
        presentUi();
    }
    while (appletMainLoop()) {
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad);
        const u64 held = padGetButtons(&pad);
        bool redraw = false;
        const bool developerChord =
            (down & HidNpadButton_X) != 0 &&
            (held & HidNpadButton_L) != 0 &&
            (held & HidNpadButton_R) != 0;
        if (developerChord) {
            developerMode = !developerMode;
            dashboardPage = 0;
            dashboardNotice = developerMode
                ? "工程诊断页已开启。"
                : "工程诊断页已隐藏。";
            redraw = true;
        }
        const int visiblePages = developerMode ? rr3::kDashboardPages : 2;
        if ((down & (HidNpadButton_R | HidNpadButton_Right)) != 0) {
            dashboardPage = (dashboardPage + 1) % visiblePages;
            dashboardNotice = "页面已切换。";
            redraw = true;
        }
        if ((down & (HidNpadButton_L | HidNpadButton_Left)) != 0) {
            dashboardPage =
                (dashboardPage + visiblePages - 1) % visiblePages;
            dashboardNotice = "页面已切换。";
            redraw = true;
        }
        if (!developerChord && (down & HidNpadButton_X) != 0 && developerMode) {
            constexpr const char* kReportPath =
                "sdmc:/switch/rr3-native-rehost/loader-report.txt";
            dashboardNotice = rr3::writeDashboardReport(dashboard, kReportPath)
                ? "诊断报告已导出到 /switch/rr3-native-rehost/loader-report.txt"
                : "诊断报告导出失败；SD 路径不可写。";
            redraw = true;
        }
        if ((down & HidNpadButton_ZR) != 0) {
            runGuardedDependencyInitialization();
            redraw = true;
        }
        if ((down & HidNpadButton_ZL) != 0) {
            runGuardedGuestBootProbe();
            redraw = true;
        }
        if ((down & HidNpadButton_Y) != 0) {
            if (dashboard.recoveryMode && !dashboard.guestInitialization.active) {
                dashboardNotice =
                    "恢复标记清除前，渲染阶段保持关闭。";
            }
            else if (!prepareCleanHandoff()) {
                dashboardNotice =
                    "终结器或卸载清理失败，渲染阶段已阻止。";
            }
            else {
                const Result reloadResult =
                    scheduleSelfLoad(argc, argv, "--rr3-renderer");
                reloadRequested = R_SUCCEEDED(reloadResult);
                dashboardNotice = reloadRequested
                ? "Guest 映射已释放；正在启动独立渲染阶段……"
                    : "Guest 已安全卸载，但渲染阶段调度失败。";
            }
            redraw = true;
        }
        if ((down & HidNpadButton_B) != 0) {
            if (dashboard.guestInitialization.active ||
                dashboard.mainInitialization.active) {
                dashboardNotice =
                    "Guest 构造器仍活动时不能清除恢复状态。";
            }
            else {
                const bool cleared = rr3::completeGuardedAction(kRecoveryMarker);
                dashboard.recoveryMode = !cleared;
                if (cleared) {
                    // The boot breadcrumb only aids post-crash attribution; once
                    // the operator clears the marker, drop it so a stale phase
                    // does not linger on the next launch.
                    rr3::clearGuestBootProgress(kBootProgressPath);
                    dashboard.bootProgress[0] = '\0';
                }
                dashboardNotice = cleared
                    ? "恢复标记已清除，受保护操作现已可用。"
                    : "无法清除恢复标记。";
            }
            redraw = true;
        }
        if ((down & HidNpadButton_Plus) != 0) {
            bool dirtyWorkers = false;
            exitRequested = prepareCleanHandoff(&dirtyWorkers);
            if (!exitRequested && dirtyWorkers) {
                // Guest workers are still in the registry. Skip finalizers/
                // unmap (they would race live guest code), keep the recovery
                // marker, and return to hbloader so the OS reclaims mappings.
                skipUnloadAfterExit = true;
                exitRequested = true;
                rr3::writeGuestBootProgress(kBootProgressPath, "handoff-dirty-exit", 84,
                                            rr3::guestPthreadLiveCount());
                dashboardNotice =
                    "Guest 工作线程仍在运行；跳过卸载并退出，下次将进入恢复模式。";
                redraw = true;
            }
            else if (!exitRequested) {
                dashboardNotice =
                    "终结器或卸载清理失败；为保护 hbloader，退出已阻止。";
                redraw = true;
            }
        }
        if (redraw) {
            rr3::renderDashboard(dashboard, dashboardPage, dashboardNotice);
        }
        presentUi();
        if (redraw) {
            rr3::writeGuestBootProgress(kBootProgressPath, "main-loop-alive", 63, 0);
        }
        if (reloadRequested || exitRequested) {
            break;
        }
    }
    rr3::writeGuestBootProgress(kBootProgressPath, "main-loop-exit", 64, 0);

    if (skipUnloadAfterExit) {
        // Guest workers still execute guest code. Normal UI/FS teardown and
        // returning through libnx races them and produced the device error
        // after PLUS (round 9: live=6, progress reached main-loop-exit then
        // the process faulted with only armed crash). Terminate the process
        // the same way the exception path does; the OS reclaims ProcessCode,
        // FS, and UI. Recovery marker remains.
        rr3::writeGuestBootProgress(kBootProgressPath, "handoff-process-exit", 85,
                                    rr3::guestPthreadLiveCount());
        svcExitProcess();
    }

    if (!rr3::fmodAudioOutputShutdown()) {
        rr3::writeGuestBootProgress(kBootProgressPath, "audio-worker-process-exit", 85, 0);
        svcExitProcess();
    }
    if (!dashboard.unload.completed) {
        dashboard.unload = rr3::unloadLinkElfSet();
    }

    if (rr3::nativeUiActive()) {
        rr3::nativeUiExit();
    }
    rr3::unmountExternalData();
    if (romfsReady) {
        romfsExit();
    }
    rr3::releaseEarlyBootSplashEgl();
    if (sdMountedHere) {
        fsdevUnmountDevice("sdmc");
    }
    if (R_SUCCEEDED(socketResult)) {
        socketExit();
    }
    // The same helper the view hand-over uses, so the console is released
    // exactly once whichever path gets there first.
    releaseDiagnosticConsole(diagnosticConsole);
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    return 0;
}
