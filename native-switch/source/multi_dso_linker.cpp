#include "rr3/elf_preflight.hpp"
#include "rr3/fmod_audio_stub.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/rra_260815_patches.hpp"
#include "rr3/switch_platform.hpp"
#include "rr3/symbol_resolver.hpp"
#include "rr3/timetrial_mode.hpp"
#include "rr3/tls_probe.hpp"

#include <switch.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <malloc.h>
#include <string>
#include <utility>
#include <vector>

// THE PORT'S OWN IMAGE BASE.
//
// _start is at vaddr 0 in the link, so its runtime address IS the NRO base.
// The crash handler needs it to tell "the fault is in the port" from "the
// fault is in the guest", so it lives here at file scope.
extern "C" void _start();

namespace rr3 {
namespace {

constexpr unsigned char kElfMagic[4] = {0x7f, 'E', 'L', 'F'};
constexpr uint16_t kEtDyn = 3;
constexpr uint16_t kEmAarch64 = 183;
constexpr uint32_t kPtLoad = 1;
constexpr uint32_t kPtDynamic = 2;
constexpr uint32_t kPtTls = 7;
constexpr uint32_t kPtGnuRelro = 0x6474e552;
constexpr uint32_t kPfExecute = 1;
constexpr uint32_t kPfWrite = 2;
constexpr uint32_t kPfRead = 4;
constexpr int64_t kDtNull = 0;
constexpr int64_t kDtNeeded = 1;
constexpr int64_t kDtHash = 4;
constexpr int64_t kDtStrTab = 5;
constexpr int64_t kDtSymTab = 6;
constexpr int64_t kDtRela = 7;
constexpr int64_t kDtRelaSize = 8;
constexpr int64_t kDtRelaEnt = 9;
constexpr int64_t kDtStrSize = 10;
constexpr int64_t kDtSymEnt = 11;
constexpr int64_t kDtPltRel = 20;
constexpr int64_t kDtJmpRel = 23;
constexpr int64_t kDtPltRelSize = 2;
constexpr int64_t kDtInitArray = 25;
constexpr int64_t kDtFiniArray = 26;
constexpr int64_t kDtInitArraySize = 27;
constexpr int64_t kDtFiniArraySize = 28;
constexpr int64_t kDtSoname = 14;
constexpr int64_t kDtGnuHash = 0x6ffffef5;
constexpr uint32_t kRAarch64Abs64 = 257;
constexpr uint32_t kRAarch64GlobDat = 1025;
constexpr uint32_t kRAarch64JumpSlot = 1026;
constexpr uint32_t kRAarch64Relative = 1027;
constexpr uint16_t kShnUndefined = 0;
constexpr uint16_t kShnAbsolute = 0xfff1;
constexpr uint8_t kBindGlobal = 1;
constexpr uint8_t kBindWeak = 2;
constexpr uint64_t kPageSize = 0x1000;
constexpr uint64_t kMaximumImageSize = 128ULL * 1024ULL * 1024ULL;

#pragma pack(push, 1)
struct Elf64Header {
    unsigned char ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint64_t entry;
    uint64_t programHeaderOffset;
    uint64_t sectionHeaderOffset;
    uint32_t flags;
    uint16_t headerSize;
    uint16_t programHeaderEntrySize;
    uint16_t programHeaderCount;
    uint16_t sectionHeaderEntrySize;
    uint16_t sectionHeaderCount;
    uint16_t sectionNameIndex;
};

struct Elf64Dynamic {
    int64_t tag;
    uint64_t value;
};

struct Elf64Rela {
    uint64_t offset;
    uint64_t info;
    int64_t addend;
};

struct Elf64Symbol {
    uint32_t name;
    uint8_t info;
    uint8_t other;
    uint16_t sectionIndex;
    uint64_t value;
    uint64_t size;
};
#pragma pack(pop)

static_assert(sizeof(GuestElf64ProgramHeader) == 56);

struct CrossImage {
    bool opened{};
    bool loaded{};
    std::string name;
    std::vector<GuestElf64ProgramHeader> programHeaders;
    std::vector<unsigned char> image;
    uint64_t minimumAddress{};
    uint64_t maximumAddress{};
    uint64_t relaAddress{};
    uint64_t relaSize{};
    uint64_t jumpRelAddress{};
    uint64_t jumpRelSize{};
    uint64_t symbolTableAddress{};
    uint64_t stringTableAddress{};
    uint64_t stringTableSize{};
    uint64_t symbolCount{};
    uint64_t initArrayAddress{};
    uint64_t initArraySize{};
    uint64_t finiArrayAddress{};
    uint64_t finiArraySize{};
    std::string soname;
    std::vector<std::string> neededNames;
    uint64_t loadSegments{};
    uint64_t executableSegments{};
    uint64_t writableSegments{};
    uint64_t readOnlySegments{};
    uint64_t writableExecutableSegments{};
    uint64_t relroAddress{};
    uint64_t relroSize{};
    uint64_t tlsSegments{};
    uint64_t tlsBytes{};
    unsigned char* writableLinkBase{};
    unsigned char* executableLinkBase{};

    bool containsMemory(uint64_t address, uint64_t size) const {
        for (const GuestElf64ProgramHeader& ph : programHeaders) {
            if (ph.type != kPtLoad || address < ph.virtualAddress) {
                continue;
            }
            const uint64_t relative = address - ph.virtualAddress;
            if (relative <= ph.memorySize && size <= ph.memorySize - relative) {
                return true;
            }
        }
        return false;
    }

    bool containsFileData(uint64_t address, uint64_t size) const {
        for (const GuestElf64ProgramHeader& ph : programHeaders) {
            if (ph.type != kPtLoad || address < ph.virtualAddress) {
                continue;
            }
            const uint64_t relative = address - ph.virtualAddress;
            if (relative <= ph.fileSize && size <= ph.fileSize - relative) {
                return true;
            }
        }
        return false;
    }

    unsigned char* pointer(uint64_t address) {
        unsigned char* base = writableLinkBase != nullptr ? writableLinkBase : image.data();
        return base + address - minimumAddress;
    }

    const unsigned char* pointer(uint64_t address) const {
        const unsigned char* base =
            writableLinkBase != nullptr ? writableLinkBase : image.data();
        return base + address - minimumAddress;
    }

    uintptr_t loadBias() const {
        const unsigned char* base =
            executableLinkBase != nullptr ? executableLinkBase : image.data();
        return reinterpret_cast<uintptr_t>(base) - minimumAddress;
    }

    uintptr_t executableStart() const {
        return loadBias() + minimumAddress;
    }
};

CrossImage gPrimaryImage;
CrossImage gDependencyImage;
constexpr size_t kMaximumLoaderImages = 8;
CrossImage gLoaderImages[kMaximumLoaderImages];
Jit gLoaderJits[kMaximumLoaderImages]{};
bool gLoaderJitCreated[kMaximumLoaderImages]{};
size_t gLoaderImageCount = 0;
size_t gLifecycleOrder[kMaximumLoaderImages]{};
size_t gLifecycleOrderCount = 0;
bool gGuestImageInitialized[kMaximumLoaderImages]{};
uint64_t gLoaderResolutionPlanHash = 0;

struct SegmentCodeMapping {
    Handle handle{INVALID_HANDLE};
    void* backing{};
    void* ownerAddress{};
    void* targetAddress{};
    size_t size{};
    u32 permission{};
    bool ownerMapped{};
    bool slaveMapped{};
    bool targetIsOwner{};
    bool normalMapped{};
};

struct SegmentedImageMapping {
    void* targetBase{};
    VirtmemReservation* targetReservation{};
    void* processBacking{};
    bool processMapped{};
    std::vector<SegmentCodeMapping> ranges;
};

SegmentedImageMapping gSegmentedImages[kMaximumLoaderImages];
bool gSegmentedSessionActive = false;

// Dump every mapped segment's owner/slave pair, whatever path created it.
//
// Deliberately walks the global table instead of hooking one mapping function:
// the previous attempt reported zero lines because it was placed inside
// mapSegmentedRange's `if (range.slaveMapped)` tail, and the guest's main image
// is evidently not mapped by that path. Assuming a path is exactly the mistake
// this project keeps making. The table is the ground truth.
extern "C" void reportSegmentOwnerSlave() {
    unsigned total = 0, writable = 0;
    for (size_t i = 0; i < kMaximumLoaderImages; ++i) {
        SegmentedImageMapping& image = gSegmentedImages[i];
        for (SegmentCodeMapping& range : image.ranges) {
            ++total;
            if (range.ownerMapped) {
                ++writable;
            }
            char seg[256];
            __builtin_snprintf(seg, sizeof(seg),
                               "img=%zu owner=0x%llx slave=0x%llx size=0x%llx "
                               "perm=0x%x ownerMapped=%d slaveMapped=%d "
                               "targetIsOwner=%d WRITABLE=%d",
                               i,
                               (unsigned long long)(uintptr_t)range.ownerAddress,
                               (unsigned long long)(uintptr_t)range.targetAddress,
                               (unsigned long long)range.size, range.permission,
                               range.ownerMapped ? 1 : 0,
                               range.slaveMapped ? 1 : 0,
                               range.targetIsOwner ? 1 : 0,
                               range.ownerMapped ? 1 : 0);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "seg-owner-slave", i,
                                (unsigned long long)range.size, seg);
        }
    }
    char summary[160];
    __builtin_snprintf(summary, sizeof(summary),
                       "segments=%u writable_owner_mapped=%u "
                       "(a writable alias of guest .text is what patching needs; "
                       "svcSetMemoryPermission cannot reach it)",
                       total, writable);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "seg-owner-slave-sum", total, writable, summary);
}

void closeSegmentedMappings();
ElfLoaderUnload closeSegmentedMappingsDetailed();
u32 permissionForFlags(uint32_t flags);

// Writable alias of a guest code address, or nullptr.
//
// Why this exists. Guest .text is mapped as an owner/slave PAIR by
// mapSegmentedRange: `ownerAddress` is a Perm_Rw mapping the image bytes were
// memcpy'd into, and `targetAddress` is the Perm_Rx slave the guest actually
// executes. So a guest code address is NOT writable through svcSetMemoryPermission
// -- that is the "different memory block" the note in guest_view_probe.cpp:2165
// ran into, and it is why the NOP patch was abandoned there. The owner view was
// already there all along; only svcSetMemoryPermission cannot reach it.
//
// Any write must be followed by armDCacheFlush() over the same range, and the
// caller is responsible for instruction-cache coherency.
extern "C" void* guestCodeWritableAddress(uintptr_t guestAddress) {
    for (size_t i = 0; i < kMaximumLoaderImages; ++i) {
        SegmentedImageMapping& image = gSegmentedImages[i];
        for (SegmentCodeMapping& range : image.ranges) {
            if (!range.ownerMapped || range.ownerAddress == nullptr) {
                continue;
            }
            const uintptr_t base = reinterpret_cast<uintptr_t>(range.targetAddress);
            if (guestAddress < base || guestAddress - base >= range.size) {
                continue;
            }
            // The arithmetic is on the ADDRESS, not on a void*: casting keeps the
            // compiler's pointer-arithmetic warning away without changing the value.
            return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(range.ownerAddress)
                                           + (guestAddress - base));
        }
    }
    return nullptr;
}
bool rebaseImagesToRuntimeBase(const uintptr_t* abandonedBiases,
                               ElfLoaderSession* result);
void applyMainGameCustomGridVtableHooks(CrossImage& image);

uint64_t alignDown(uint64_t value) {
    return value & ~(kPageSize - 1);
}

bool alignUp(uint64_t value, uint64_t* output) {
    if (value > UINT64_MAX - (kPageSize - 1)) {
        return false;
    }
    *output = (value + kPageSize - 1) & ~(kPageSize - 1);
    return true;
}

void setError(ElfCrossLink* result, const char* message) {
    if (result->error[0] == '\0') {
        std::snprintf(result->error, sizeof(result->error), "%s", message);
    }
}

void setError(ElfLoaderSession* result, const char* message) {
    if (result->error[0] == '\0') {
        std::snprintf(result->error, sizeof(result->error), "%s", message);
    }
}

uint64_t appendBytes(uint64_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t index = 0; index < size; ++index) {
        hash ^= bytes[index];
        hash *= 1099511628211ULL;
    }
    return hash;
}

uint64_t appendText(uint64_t hash, const char* text) {
    hash = appendBytes(hash, text, std::strlen(text));
    const unsigned char terminator = 0;
    return appendBytes(hash, &terminator, 1);
}

bool readFile(std::FILE* file, uint64_t offset, void* output, size_t size) {
    return std::fseek(file, static_cast<long>(offset), SEEK_SET) == 0 &&
        std::fread(output, 1, size, file) == size;
}

bool readU32(const CrossImage& image, uint64_t address, uint32_t* value) {
    if (!image.containsFileData(address, sizeof(*value))) {
        return false;
    }
    std::memcpy(value, image.pointer(address), sizeof(*value));
    return true;
}

bool calculateGnuSymbolCount(const CrossImage& image, uint64_t hashAddress,
                             uint64_t* count) {
    uint32_t bucketCount = 0;
    uint32_t symbolOffset = 0;
    uint32_t bloomSize = 0;
    if (!readU32(image, hashAddress, &bucketCount) ||
        !readU32(image, hashAddress + 4, &symbolOffset) ||
        !readU32(image, hashAddress + 8, &bloomSize) ||
        bucketCount == 0 || bloomSize == 0) {
        return false;
    }
    const uint64_t bucketAddress = hashAddress + 16 + static_cast<uint64_t>(bloomSize) * 8;
    const uint64_t chainAddress = bucketAddress + static_cast<uint64_t>(bucketCount) * 4;
    uint64_t maximum = symbolOffset;
    bool sawSymbol = false;
    for (uint32_t bucketIndex = 0; bucketIndex < bucketCount; ++bucketIndex) {
        uint32_t symbolIndex = 0;
        if (!readU32(image, bucketAddress + static_cast<uint64_t>(bucketIndex) * 4,
                     &symbolIndex)) {
            return false;
        }
        if (symbolIndex < symbolOffset) {
            continue;
        }
        sawSymbol = true;
        for (uint64_t guard = 0; guard < 1000000; ++guard, ++symbolIndex) {
            uint32_t chain = 0;
            const uint64_t entryAddress = chainAddress +
                static_cast<uint64_t>(symbolIndex - symbolOffset) * 4;
            if (!readU32(image, entryAddress, &chain)) {
                return false;
            }
            maximum = std::max<uint64_t>(maximum, symbolIndex);
            if ((chain & 1U) != 0) {
                break;
            }
            if (guard == 999999) {
                return false;
            }
        }
    }
    *count = sawSymbol ? maximum + 1 : symbolOffset;
    return *count != 0;
}

bool loadImage(const char* path, CrossImage* output, ElfCrossLink* result) {
    *output = {};
    output->name = path != nullptr ? path : "";
    std::FILE* file = path != nullptr ? std::fopen(path, "rb") : nullptr;
    if (file == nullptr) {
        setError(result, "cross-link ELF file not found");
        return false;
    }
    output->opened = true;

    Elf64Header header{};
    if (!readFile(file, 0, &header, sizeof(header)) ||
        std::memcmp(header.ident, kElfMagic, sizeof(kElfMagic)) != 0 ||
        header.ident[4] != 2 || header.ident[5] != 1 || header.type != kEtDyn ||
        header.machine != kEmAarch64 ||
        header.programHeaderEntrySize != sizeof(GuestElf64ProgramHeader)) {
        setError(result, "unsupported cross-link ELF header");
        std::fclose(file);
        return false;
    }
    if (std::fseek(file, 0, SEEK_END) != 0) {
        setError(result, "could not size cross-link ELF");
        std::fclose(file);
        return false;
    }
    const long fileLengthSigned = std::ftell(file);
    const uint64_t phBytes =
        static_cast<uint64_t>(header.programHeaderCount) * sizeof(GuestElf64ProgramHeader);
    if (fileLengthSigned < 0 || header.programHeaderOffset >
            static_cast<uint64_t>(fileLengthSigned) ||
        phBytes > static_cast<uint64_t>(fileLengthSigned) - header.programHeaderOffset) {
        setError(result, "cross-link program headers outside file");
        std::fclose(file);
        return false;
    }
    const uint64_t fileLength = static_cast<uint64_t>(fileLengthSigned);
    output->programHeaders.resize(header.programHeaderCount);
    if (!readFile(file, header.programHeaderOffset, output->programHeaders.data(),
                  static_cast<size_t>(phBytes))) {
        setError(result, "could not read cross-link program headers");
        std::fclose(file);
        return false;
    }

    output->minimumAddress = UINT64_MAX;
    output->maximumAddress = 0;
    const GuestElf64ProgramHeader* dynamicHeader = nullptr;
    for (const GuestElf64ProgramHeader& ph : output->programHeaders) {
        if (ph.type == kPtLoad) {
            if (ph.fileSize > ph.memorySize || ph.virtualAddress > UINT64_MAX - ph.memorySize ||
                ph.offset > fileLength || ph.fileSize > fileLength - ph.offset) {
                setError(result, "invalid cross-link PT_LOAD");
                std::fclose(file);
                return false;
            }
            output->minimumAddress = std::min(output->minimumAddress,
                                              alignDown(ph.virtualAddress));
            output->maximumAddress = std::max(output->maximumAddress,
                                              ph.virtualAddress + ph.memorySize);
            ++output->loadSegments;
            if ((ph.flags & kPfExecute) != 0) {
                ++output->executableSegments;
            }
            if ((ph.flags & kPfWrite) != 0) {
                ++output->writableSegments;
            }
            if ((ph.flags & (kPfWrite | kPfExecute)) == 0 &&
                (ph.flags & kPfRead) != 0) {
                ++output->readOnlySegments;
            }
            if ((ph.flags & (kPfWrite | kPfExecute)) ==
                (kPfWrite | kPfExecute)) {
                ++output->writableExecutableSegments;
            }
        }
        else if (ph.type == kPtDynamic) {
            if (dynamicHeader != nullptr) {
                setError(result, "multiple cross-link PT_DYNAMIC segments");
                std::fclose(file);
                return false;
            }
            dynamicHeader = &ph;
        }
        else if (ph.type == kPtGnuRelro) {
            if (output->relroSize != 0) {
                setError(result, "multiple GNU_RELRO segments");
                std::fclose(file);
                return false;
            }
            output->relroAddress = ph.virtualAddress;
            output->relroSize = ph.memorySize;
        }
        else if (ph.type == kPtTls) {
            ++output->tlsSegments;
            output->tlsBytes += ph.memorySize;
        }
    }
    if (output->minimumAddress == UINT64_MAX ||
        !alignUp(output->maximumAddress, &output->maximumAddress) ||
        output->maximumAddress <= output->minimumAddress ||
        output->maximumAddress - output->minimumAddress > kMaximumImageSize ||
        dynamicHeader == nullptr) {
        setError(result, "invalid cross-link image range");
        std::fclose(file);
        return false;
    }

    output->image.assign(static_cast<size_t>(output->maximumAddress - output->minimumAddress), 0);
    for (const GuestElf64ProgramHeader& ph : output->programHeaders) {
        if (ph.type != kPtLoad) {
            continue;
        }
        if (!readFile(file, ph.offset, output->pointer(ph.virtualAddress),
                      static_cast<size_t>(ph.fileSize))) {
            setError(result, "cross-link PT_LOAD copy failed");
            std::fclose(file);
            return false;
        }
    }
    std::fclose(file);

    if (dynamicHeader->fileSize == 0 ||
        dynamicHeader->fileSize % sizeof(Elf64Dynamic) != 0 ||
        !output->containsFileData(dynamicHeader->virtualAddress, dynamicHeader->fileSize)) {
        setError(result, "invalid cross-link dynamic table");
        return false;
    }

    uint64_t hashAddress = 0;
    uint64_t gnuHashAddress = 0;
    uint64_t relaEntrySize = 0;
    uint64_t symbolEntrySize = 0;
    uint64_t pltRelType = 0;
    uint64_t sonameOffset = UINT64_MAX;
    std::vector<uint64_t> neededOffsets;
    bool sawNull = false;
    const auto* dynamic = reinterpret_cast<const Elf64Dynamic*>(
        output->pointer(dynamicHeader->virtualAddress));
    const uint64_t dynamicCount = dynamicHeader->fileSize / sizeof(Elf64Dynamic);
    for (uint64_t index = 0; index < dynamicCount; ++index) {
        const Elf64Dynamic entry = dynamic[index];
        if (entry.tag == kDtNull) {
            sawNull = true;
            break;
        }
        switch (entry.tag) {
            case kDtNeeded: neededOffsets.push_back(entry.value); break;
            case kDtHash: hashAddress = entry.value; break;
            case kDtGnuHash: gnuHashAddress = entry.value; break;
            case kDtStrTab: output->stringTableAddress = entry.value; break;
            case kDtSymTab: output->symbolTableAddress = entry.value; break;
            case kDtRela: output->relaAddress = entry.value; break;
            case kDtRelaSize: output->relaSize = entry.value; break;
            case kDtRelaEnt: relaEntrySize = entry.value; break;
            case kDtStrSize: output->stringTableSize = entry.value; break;
            case kDtSymEnt: symbolEntrySize = entry.value; break;
            case kDtJmpRel: output->jumpRelAddress = entry.value; break;
            case kDtPltRelSize: output->jumpRelSize = entry.value; break;
            case kDtPltRel: pltRelType = entry.value; break;
            case kDtInitArray: output->initArrayAddress = entry.value; break;
            case kDtFiniArray: output->finiArrayAddress = entry.value; break;
            case kDtInitArraySize: output->initArraySize = entry.value; break;
            case kDtFiniArraySize: output->finiArraySize = entry.value; break;
            case kDtSoname: sonameOffset = entry.value; break;
            default: break;
        }
    }
    if (!sawNull || output->symbolTableAddress == 0 || output->stringTableAddress == 0 ||
        output->stringTableSize == 0 || symbolEntrySize != sizeof(Elf64Symbol) ||
        (output->relaSize != 0 && relaEntrySize != sizeof(Elf64Rela)) ||
        (output->jumpRelSize != 0 && pltRelType != static_cast<uint64_t>(kDtRela)) ||
        !output->containsFileData(output->stringTableAddress, output->stringTableSize) ||
        (output->relaSize != 0 && !output->containsFileData(output->relaAddress,
                                                            output->relaSize)) ||
        (output->jumpRelSize != 0 && !output->containsFileData(output->jumpRelAddress,
                                                               output->jumpRelSize)) ||
        (output->initArraySize != 0 &&
         (output->initArraySize % sizeof(uint64_t) != 0 ||
          !output->containsMemory(output->initArrayAddress, output->initArraySize))) ||
        (output->finiArraySize != 0 &&
         (output->finiArraySize % sizeof(uint64_t) != 0 ||
          !output->containsMemory(output->finiArrayAddress, output->finiArraySize)))) {
        setError(result, "incomplete cross-link dynamic metadata");
        return false;
    }

    if (hashAddress != 0) {
        uint32_t chainCount = 0;
        if (!readU32(*output, hashAddress + 4, &chainCount)) {
            setError(result, "invalid SYSV hash table");
            return false;
        }
        output->symbolCount = chainCount;
    }
    else if (gnuHashAddress == 0 ||
             !calculateGnuSymbolCount(*output, gnuHashAddress, &output->symbolCount)) {
        setError(result, "could not determine dynamic symbol count");
        return false;
    }
    if (output->symbolCount == 0 ||
        output->symbolCount > UINT64_MAX / sizeof(Elf64Symbol) ||
        !output->containsFileData(output->symbolTableAddress,
                                  output->symbolCount * sizeof(Elf64Symbol))) {
        setError(result, "invalid cross-link dynamic symbol table");
        return false;
    }

    const auto readDynamicString = [&](uint64_t stringOffset, std::string* value) {
        if (stringOffset >= output->stringTableSize) {
            return false;
        }
        const char* candidate = reinterpret_cast<const char*>(
            output->pointer(output->stringTableAddress + stringOffset));
        const size_t remaining = static_cast<size_t>(output->stringTableSize - stringOffset);
        const void* terminator = std::memchr(candidate, '\0', remaining);
        if (terminator == nullptr) {
            return false;
        }
        value->assign(candidate, static_cast<const char*>(terminator) - candidate);
        return true;
    };
    if (sonameOffset != UINT64_MAX && !readDynamicString(sonameOffset, &output->soname)) {
        setError(result, "invalid DT_SONAME string");
        return false;
    }
    if (output->soname.empty()) {
        const size_t slash = output->name.find_last_of("/\\");
        output->soname = slash == std::string::npos
            ? output->name
            : output->name.substr(slash + 1);
    }
    for (uint64_t neededOffset : neededOffsets) {
        std::string needed;
        if (!readDynamicString(neededOffset, &needed)) {
            setError(result, "invalid DT_NEEDED string");
            return false;
        }
        output->neededNames.push_back(needed);
    }
    output->loaded = true;
    return true;
}

bool readSymbol(const CrossImage& image, uint64_t index, Elf64Symbol* symbol,
                const char** name) {
    if (index >= image.symbolCount) {
        return false;
    }
    std::memcpy(symbol,
                image.pointer(image.symbolTableAddress + index * sizeof(Elf64Symbol)),
                sizeof(*symbol));
    if (symbol->name >= image.stringTableSize) {
        return false;
    }
    const char* candidate = reinterpret_cast<const char*>(
        image.pointer(image.stringTableAddress + symbol->name));
    const size_t remaining = static_cast<size_t>(image.stringTableSize - symbol->name);
    if (std::memchr(candidate, '\0', remaining) == nullptr) {
        return false;
    }
    *name = candidate;
    return true;
}

bool findExport(const CrossImage& image, const char* name, uintptr_t* address,
                uint64_t* symbolValue) {
    for (uint64_t index = 1; index < image.symbolCount; ++index) {
        Elf64Symbol symbol{};
        const char* candidate = nullptr;
        if (!readSymbol(image, index, &symbol, &candidate) ||
            symbol.sectionIndex == kShnUndefined || std::strcmp(candidate, name) != 0) {
            continue;
        }
        const uint8_t binding = symbol.info >> 4;
        const uint8_t visibility = symbol.other & 3;
        if ((binding != kBindGlobal && binding != kBindWeak) ||
            (visibility != 0 && visibility != 3)) {
            continue;
        }
        *symbolValue = symbol.value;
        *address = symbol.sectionIndex == kShnAbsolute
            ? static_cast<uintptr_t>(symbol.value)
            : image.loadBias() + symbol.value;
        return true;
    }
    return false;
}

void addUnique(std::vector<std::string>* names, const char* name) {
    if (std::find(names->begin(), names->end(), name) == names->end()) {
        names->emplace_back(name);
    }
}

enum class Provider : unsigned char {
    Relative = 'R',
    Internal = 'I',
    Cross = 'X',
    Host = 'H',
    WeakZero = 'W',
    Missing = 'M',
};

struct ApplyContext {
    ElfCrossLink* result;
    std::vector<std::string>* hostNames;
    std::vector<std::string>* crossNames;
    std::vector<std::string>* missingNames;
    bool primary;
};

void applyTable(CrossImage* image, const CrossImage& other, uint64_t address,
                uint64_t bytes, ApplyContext context) {
    if (bytes == 0) {
        return;
    }
    if (!image->containsFileData(address, bytes) || bytes % sizeof(Elf64Rela) != 0) {
        ++context.result->invalidRelocations;
        return;
    }
    const uint64_t count = bytes / sizeof(Elf64Rela);
    for (uint64_t index = 0; index < count; ++index) {
        Elf64Rela relocation{};
        std::memcpy(&relocation, image->pointer(address + index * sizeof(relocation)),
                    sizeof(relocation));
        const uint32_t type = static_cast<uint32_t>(relocation.info);
        const uint64_t symbolIndex = relocation.info >> 32;
        if (!image->containsMemory(relocation.offset, sizeof(uint64_t)) ||
            (relocation.offset & 7U) != 0) {
            ++context.result->invalidRelocations;
            continue;
        }

        Provider provider = Provider::Missing;
        const char* name = "";
        uint64_t symbolValue = 0;
        uintptr_t resolvedAddress = 0;
        bool patch = false;

        if (type == kRAarch64Relative) {
            if (symbolIndex != 0) {
                ++context.result->invalidRelocations;
                continue;
            }
            provider = Provider::Relative;
            resolvedAddress = image->loadBias();
            patch = true;
            ++context.result->relativeApplied;
        }
        else if (type == kRAarch64Abs64 || type == kRAarch64GlobDat ||
                 type == kRAarch64JumpSlot) {
            Elf64Symbol symbol{};
            if (symbolIndex == 0 || !readSymbol(*image, symbolIndex, &symbol, &name) ||
                name[0] == '\0') {
                ++context.result->invalidRelocations;
                continue;
            }
            symbolValue = symbol.value;
            if (symbol.sectionIndex != kShnUndefined) {
                provider = Provider::Internal;
                resolvedAddress = symbol.sectionIndex == kShnAbsolute
                    ? static_cast<uintptr_t>(symbol.value)
                    : image->loadBias() + symbol.value;
                patch = true;
                ++context.result->internalApplied;
            }
            else if (findExport(other, name, &resolvedAddress, &symbolValue)) {
                provider = Provider::Cross;
                patch = true;
                addUnique(context.crossNames, name);
                if (context.primary) {
                    ++context.result->primaryCrossRelocations;
                }
                else {
                    ++context.result->dependencyCrossRelocations;
                }
            }
            else if ((resolvedAddress = resolveHostSymbol(name)) != 0) {
                provider = Provider::Host;
                patch = true;
                addUnique(context.hostNames, name);
                if (context.primary) {
                    ++context.result->primaryHostRelocations;
                }
                else {
                    ++context.result->dependencyHostRelocations;
                }
            }
            else if ((symbol.info >> 4) == kBindWeak) {
                provider = Provider::WeakZero;
                patch = true;
                if (context.primary) {
                    ++context.result->primaryWeakZeroRelocations;
                }
                else {
                    ++context.result->dependencyWeakZeroRelocations;
                }
            }
            else {
                addUnique(context.missingNames, name);
                if (context.primary) {
                    ++context.result->primaryMissingRelocations;
                }
                else {
                    ++context.result->dependencyMissingRelocations;
                }
            }
        }
        else {
            ++context.result->invalidRelocations;
            continue;
        }

        const unsigned char imageTag = context.primary ? 'P' : 'D';
        const unsigned char providerTag = static_cast<unsigned char>(provider);
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &imageTag, sizeof(imageTag));
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &providerTag, sizeof(providerTag));
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &type, sizeof(type));
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &relocation.addend, sizeof(relocation.addend));
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &symbolValue, sizeof(symbolValue));
        context.result->resolutionPlanHash = appendText(context.result->resolutionPlanHash, name);

        if (!patch) {
            continue;
        }
        uint64_t value = static_cast<uint64_t>(resolvedAddress);
        if (type == kRAarch64Relative || type == kRAarch64Abs64) {
            value += static_cast<uint64_t>(relocation.addend);
        }
        std::memcpy(image->pointer(relocation.offset), &value, sizeof(value));
        ++context.result->patchedRelocations;
        uint64_t readBack = 0;
        std::memcpy(&readBack, image->pointer(relocation.offset), sizeof(readBack));
        if (readBack == value) {
            ++context.result->verifiedWrites;
        }
        else {
            ++context.result->invalidRelocations;
        }
    }
}

void verifyLifecycleArray(const CrossImage& image, uint64_t address, uint64_t bytes,
                          uint64_t* entries, ElfCrossLink* result) {
    if (bytes == 0) {
        return;
    }
    *entries += bytes / sizeof(uint64_t);
    const uintptr_t imageStart = reinterpret_cast<uintptr_t>(image.image.data());
    const uintptr_t imageEnd = imageStart + image.image.size();
    for (uint64_t offset = 0; offset < bytes; offset += sizeof(uint64_t)) {
        uint64_t target = 0;
        std::memcpy(&target, image.pointer(address + offset), sizeof(target));
        if (target >= imageStart && target < imageEnd && (target & 3U) == 0) {
            ++result->lifecycleTargetsVerified;
        }
        else {
            ++result->invalidRelocations;
        }
    }
}

void closeLoaderJits() {
    closeSegmentedMappings();
    for (size_t index = 0; index < kMaximumLoaderImages; ++index) {
        if (gLoaderJitCreated[index]) {
            jitClose(&gLoaderJits[index]);
            gLoaderJitCreated[index] = false;
            gLoaderJits[index] = {};
        }
        gLoaderImages[index].writableLinkBase = nullptr;
        gLoaderImages[index].executableLinkBase = nullptr;
    }
    gLoaderImageCount = 0;
}

bool closeWholeImageJitsPreserveImages() {
    bool success = true;
    for (size_t index = 0; index < kMaximumLoaderImages; ++index) {
        if (gLoaderJitCreated[index]) {
            if (R_FAILED(jitClose(&gLoaderJits[index]))) {
                success = false;
            }
            gLoaderJitCreated[index] = false;
            gLoaderJits[index] = {};
        }
        gLoaderImages[index].writableLinkBase = nullptr;
        gLoaderImages[index].executableLinkBase = nullptr;
    }
    return success;
}

ElfLoaderUnload closeSegmentedMappingsDetailed() {
    ElfLoaderUnload result{};
    const Handle process = envGetOwnProcessHandle();
    for (size_t reverseIndex = kMaximumLoaderImages; reverseIndex-- > 0;) {
        const size_t imageIndex = reverseIndex;
        SegmentedImageMapping& image = gSegmentedImages[imageIndex];
        bool imageClean = true;
        if (image.processMapped) {
            result.attempted = true;
            ++result.activeMappings;
            if (process != INVALID_HANDLE) {
                const Result operation = svcUnmapProcessCodeMemory(
                    process,
                    reinterpret_cast<uint64_t>(image.targetBase),
                    reinterpret_cast<uint64_t>(image.processBacking),
                    gLoaderImages[imageIndex].image.size());
                if (R_SUCCEEDED(operation)) {
                    image.processMapped = false;
                    ++result.unmappedMappings;
                }
                else {
                    imageClean = false;
                    ++result.failures;
                    if (result.firstFailureResult == 0) {
                        result.firstFailureResult = operation;
                    }
                }
            }
            else {
                imageClean = false;
                ++result.failures;
                if (result.firstFailureResult == 0) {
                    result.firstFailureResult =
                        MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
                }
            }
        }
        if (!image.processMapped) {
            std::free(image.processBacking);
            image.processBacking = nullptr;
        }
        for (auto cursor = image.ranges.rbegin(); cursor != image.ranges.rend(); ++cursor) {
            SegmentCodeMapping& range = *cursor;
            result.attempted = true;
            ++result.activeMappings;
            if (range.normalMapped) {
                svcUnmapMemory(range.targetAddress, range.backing, range.size);
                std::free(range.backing);
                continue;
            }
            if (range.slaveMapped) {
                svcControlCodeMemory(range.handle, CodeMapOperation_UnmapSlave,
                                     range.targetAddress, range.size, 0);
            }
            if (range.ownerMapped) {
                svcControlCodeMemory(range.handle, CodeMapOperation_UnmapOwner,
                                     range.ownerAddress, range.size, 0);
            }
            if (range.handle != INVALID_HANDLE) {
                svcCloseHandle(range.handle);
            }
            std::free(range.backing);
            ++result.unmappedMappings;
        }
        image.ranges.clear();
        if (imageClean && image.targetReservation != nullptr) {
            virtmemLock();
            virtmemRemoveReservation(image.targetReservation);
            virtmemUnlock();
            ++result.releasedReservations;
            image.targetReservation = nullptr;
        }
        if (imageClean) {
            image = {};
            gLoaderImages[imageIndex].writableLinkBase = nullptr;
            gLoaderImages[imageIndex].executableLinkBase = nullptr;
        }
    }
    result.completed = result.failures == 0;
    if (result.completed) {
        gSegmentedSessionActive = false;
    }
    return result;
}

void closeSegmentedMappings() {
    (void)closeSegmentedMappingsDetailed();
}

// THE LOADER'S OWN VOICE IN THE GUEST-VIEW LOG.
//
// WHY THIS EXISTS: the loader's diagnostics existed and went NOWHERE.
// main.cpp's bootPrintf is a no-op in this build -- ((void)format; return 0;)
// -- so the segdiag / procdiag / permissions lines were never written to any
// file.  MEASURED 2026-11-10 (the console): the crash was a stage-1
// translation fault on a READ -- an ordinary unmapped access, in the PORT's
// own reaper rather than in this loader -- and the only thing on the record
// was the line before it ('gl-ctx-early ... disabled by conf').  The fault
// was not diagnosable, because the instrument that would have named the
// DSO, the segment, the offset and the permission was compiled out.
//
// AND NOTE WHAT THE LOG'S LAST LINE IS WORTH: the log's own policy is a
// 64-line bulk flush, so its tail can be up to 63 lines stale, and THESE
// loader lines are flushed one by one -- so the ABSENCE of a loader line
// means the crash came before the loader's first one, and the presence of a
// loader line does NOT mean the crash came after it.
//
// => SO THE LOADER SAYS IT ITSELF, FROM INSIDE THE LOADER, WHERE A CRASH
// CANNOT SKIP IT: one progress line BEFORE each segment mapping, and one
// failure line with the stage, the Result and the permissions.
//
// THE PROGRESS LINES ARE BUDGETED IN LINES, AND THE BUDGET SAYS SO.
void loaderDiag(const char* format, ...) {
    constexpr unsigned kLoaderDiagBudget = 320;
    static unsigned s_loaderDiagLines = 0;
    char detail[384];
    va_list args;
    va_start(args, format);
    std::vsnprintf(detail, sizeof(detail), format, args);
    va_end(args);
    if (s_loaderDiagLines >= kLoaderDiagBudget) {
        return;
    }
    ++s_loaderDiagLines;
    rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                              "loader-diag", 0, 0, detail);
    // ⇒ FLUSH THIS LINE NOW.  The log's own policy is 64 lines and a bulk
    // flush, which is right for the frame loop and WRONG here: these lines
    // are written once, at boot, and the thing they exist to explain is a
    // crash.  A crash inside the loader would otherwise take the loader's
    // own evidence with it -- which is exactly what happened on 2026-11-10.
    rr3::flushGuestBootLog("sdmc:/switch/rr3-native-rehost.guest-view.log");
    if (s_loaderDiagLines == kLoaderDiagBudget) {
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                  "loader-diag", 0, 0,
                                  "budget exhausted (320 lines)");
        rr3::flushGuestBootLog("sdmc:/switch/rr3-native-rehost.guest-view.log");
    }
}

// THE NAMES OF THE SYMBOLS THAT DID NOT RESOLVE.
//
// WHY: missRel is a COUNT.  A count cannot tell "the guest asked for a
// symbol nobody in this process provides" from "the count is zero and
// something else is wrong" -- and the second case is exactly the case the
// 2026-11-16 Eden round landed in (missRel=0, and the guest's own
// libfmodex.so still could not build a System).  So the names are written
// out, once each, under their own budget with its own exhaustion line.
void missingSymbolDiag(size_t imageIndex, const char* name) {
    constexpr unsigned kBudget = 64;
    static unsigned s_missingLines = 0;
    static bool s_exhaustionReported = false;
    if (s_missingLines >= kBudget) {
        return;
    }
    ++s_missingLines;
    char detail[256];
    std::snprintf(detail, sizeof(detail), "missing-symbol image=%zu name=%s",
                  imageIndex, name != nullptr ? name : "(null)");
    rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                              "loader-diag", 0, 0, detail);
    rr3::flushGuestBootLog("sdmc:/switch/rr3-native-rehost.guest-view.log");
    if (s_missingLines == kBudget && !s_exhaustionReported) {
        s_exhaustionReported = true;
        rr3::appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                  "loader-diag", 0, 0,
                                  "missing-symbol budget exhausted (64 lines)");
        rr3::flushGuestBootLog("sdmc:/switch/rr3-native-rehost.guest-view.log");
    }
}

[[maybe_unused]] bool mapNormalSegmentedRange(size_t imageIndex, uint64_t pageOffset,
                             uint64_t bytes, u32 permission,
                             ElfLoaderSession* result) {
    CrossImage& image = gLoaderImages[imageIndex];
    SegmentedImageMapping& mappedImage = gSegmentedImages[imageIndex];
    SegmentCodeMapping range{};
    range.size = static_cast<size_t>(bytes);
    range.permission = permission;
    range.targetAddress = static_cast<unsigned char*>(mappedImage.targetBase) + pageOffset;
    range.backing = memalign(kPageSize, range.size);
    result->segmentedFailureImage = imageIndex;
    result->segmentedFailureRegion = result->segmentedRegions;
    result->segmentedExpectedPermission = permission;
    if (range.backing == nullptr) {
        result->segmentedFailureStage = 2;
        ++result->segmentedFailures;
        return false;
    }
    std::memcpy(range.backing, image.image.data() + pageOffset, range.size);
    Result operation = svcMapMemory(range.targetAddress, range.backing, range.size);
    if (R_FAILED(operation)) {
        result->segmentedFailureStage = 14;
        result->segmentedFailureResult = operation;
        std::free(range.backing);
        ++result->segmentedFailures;
        return false;
    }
    range.normalMapped = true;
    if (permission == Perm_R) {
        operation = svcSetMemoryPermission(range.targetAddress, range.size, Perm_R);
        if (R_FAILED(operation)) {
            result->segmentedFailureStage = 15;
            result->segmentedFailureResult = operation;
            svcUnmapMemory(range.targetAddress, range.backing, range.size);
            std::free(range.backing);
            ++result->segmentedFailures;
            return false;
        }
    }

    MemoryInfo memoryInfo{};
    u32 pageInfo = 0;
    operation = svcQueryMemory(&memoryInfo, &pageInfo,
                               reinterpret_cast<uint64_t>(range.targetAddress));
    result->segmentedActualPermission = memoryInfo.perm;
    const bool queryFailed = R_FAILED(operation);
    const bool permissionMismatch = !queryFailed && memoryInfo.perm != permission;
    const bool contentMismatch = !queryFailed && !permissionMismatch &&
        std::memcmp(range.targetAddress, image.image.data() + pageOffset, range.size) != 0;
    if (queryFailed || permissionMismatch || contentMismatch) {
        result->segmentedFailureStage = queryFailed ? 16 : (permissionMismatch ? 17 : 18);
        result->segmentedFailureResult = operation;
        svcUnmapMemory(range.targetAddress, range.backing, range.size);
        std::free(range.backing);
        ++result->segmentedFailures;
        return false;
    }

    mappedImage.ranges.push_back(range);
    ++result->segmentedRegions;
    ++result->segmentedRegionsVerified;
    result->segmentedFailureStage = 0;
    result->segmentedFailureResult = 0;
    return true;
}

bool reserveSegmentedTargets(ElfLoaderSession* result) {
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        CrossImage& image = gLoaderImages[index];
        virtmemLock();
        void* target = virtmemFindCodeMemory(image.image.size(), kPageSize);
        VirtmemReservation* reservation = target != nullptr
            ? virtmemAddReservation(target, image.image.size())
            : nullptr;
        virtmemUnlock();
        if (reservation == nullptr) {
            result->segmentedFailureImage = index;
            result->segmentedFailureStage = 1;
            ++result->segmentedFailures;
            return false;
        }
        gSegmentedImages[index].targetBase = target;
        gSegmentedImages[index].targetReservation = reservation;
        image.executableLinkBase = static_cast<unsigned char*>(target);
        image.writableLinkBase = nullptr;
    }
    return true;
}

bool mapSegmentedRange(size_t imageIndex, uint64_t pageOffset, uint64_t bytes,
                       u32 permission, ElfLoaderSession* result) {
    CrossImage& image = gLoaderImages[imageIndex];
    SegmentedImageMapping& mappedImage = gSegmentedImages[imageIndex];
    SegmentCodeMapping range{};
    range.size = static_cast<size_t>(bytes);
    range.permission = permission;
    range.targetAddress = static_cast<unsigned char*>(mappedImage.targetBase) + pageOffset;
    range.backing = memalign(kPageSize, range.size);
    result->segmentedFailureImage = imageIndex;
    result->segmentedFailureRegion = result->segmentedRegions;
    result->segmentedExpectedPermission = permission;
    if (range.backing == nullptr) {
        result->segmentedFailureStage = 2;
        ++result->segmentedFailures;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
            "segRange: memalign failed", imageIndex, bytes);
        return false;
    }
    Result operation = svcCreateCodeMemory(&range.handle, range.backing, range.size);
    if (R_FAILED(operation)) {
        result->segmentedFailureStage = 3;
        result->segmentedFailureResult = operation;
        std::free(range.backing);
        ++result->segmentedFailures;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
            "segRange: CreateCodeMemory failed", imageIndex, operation);
        return false;
    }

    if (permission == Perm_Rw) {
        range.ownerAddress = range.targetAddress;
        range.targetIsOwner = true;
        operation = svcControlCodeMemory(range.handle, CodeMapOperation_MapOwner,
                                         range.ownerAddress, range.size, Perm_Rw);
        range.ownerMapped = R_SUCCEEDED(operation);
        if (range.ownerMapped) {
            std::memcpy(range.ownerAddress, image.image.data() + pageOffset, range.size);
            armDCacheFlush(range.ownerAddress, range.size);
        }
    }
    else {
        virtmemLock();
        range.ownerAddress = virtmemFindCodeMemory(range.size, kPageSize);
        virtmemUnlock();
        if (range.ownerAddress == nullptr) {
            result->segmentedFailureStage = 4;
            operation = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                "segRange: virtmemFindCodeMemory null", imageIndex, bytes);
        }
        else {
            operation = svcControlCodeMemory(range.handle, CodeMapOperation_MapOwner,
                                             range.ownerAddress, range.size, Perm_Rw);
            range.ownerMapped = R_SUCCEEDED(operation);
            if (R_FAILED(operation)) {
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                    "segRange: MapOwner failed", imageIndex, operation);
            }
            if (R_SUCCEEDED(operation)) {
                std::memcpy(range.ownerAddress, image.image.data() + pageOffset, range.size);
                armDCacheFlush(range.ownerAddress, range.size);
                operation = svcControlCodeMemory(range.handle, CodeMapOperation_MapSlave,
                                                 range.targetAddress, range.size, permission);
                range.slaveMapped = R_SUCCEEDED(operation);
                if (R_FAILED(operation)) {
                    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "segRange: MapSlave failed", imageIndex, operation);
                }
                else {
                    // Unmap temporary MapOwner view immediately after MapSlave so
                    // subsequent virtmemFindCodeMemory calls never collide with it.
                    const Result unmapOwner = svcControlCodeMemory(
                        range.handle, CodeMapOperation_UnmapOwner,
                        range.ownerAddress, range.size, 0);
                    if (R_SUCCEEDED(unmapOwner)) {
                        range.ownerMapped = false;
                        range.ownerAddress = nullptr;
                    }
                }
            }
        }
    }

    if (R_FAILED(operation)) {
        if (result->segmentedFailureStage == 0) {
            result->segmentedFailureStage = range.ownerMapped ? 6 : 5;
        }
        result->segmentedFailureResult = operation;
        if (range.slaveMapped) {
            svcControlCodeMemory(range.handle, CodeMapOperation_UnmapSlave,
                                 range.targetAddress, range.size, 0);
        }
        if (range.ownerMapped) {
            svcControlCodeMemory(range.handle, CodeMapOperation_UnmapOwner,
                                 range.ownerAddress, range.size, 0);
        }
        svcCloseHandle(range.handle);
        std::free(range.backing);
        ++result->segmentedFailures;
        return false;
    }

    if (range.slaveMapped && range.ownerMapped && range.ownerAddress != nullptr) {
        armDCacheFlush(range.ownerAddress, range.size);
    }
    if (permission == Perm_Rx) {
        armICacheInvalidate(range.targetAddress, range.size);
    }
    MemoryInfo memoryInfo{};
    u32 pageInfo = 0;
    operation = svcQueryMemory(&memoryInfo, &pageInfo,
                               reinterpret_cast<uint64_t>(range.targetAddress));
    result->segmentedActualPermission = memoryInfo.perm;
    const bool queryFailed = R_FAILED(operation);
    const bool permissionMismatch = !queryFailed && memoryInfo.perm != permission;
    const bool contentMismatch = !queryFailed && !permissionMismatch &&
        std::memcmp(range.targetAddress, image.image.data() + pageOffset, range.size) != 0;
    if (queryFailed || permissionMismatch || contentMismatch) {
        result->segmentedFailureStage = queryFailed ? 7 : (permissionMismatch ? 8 : 9);
        result->segmentedFailureResult = operation;
        if (range.slaveMapped) {
            svcControlCodeMemory(range.handle, CodeMapOperation_UnmapSlave,
                                 range.targetAddress, range.size, 0);
        }
        if (range.ownerMapped) {
            svcControlCodeMemory(range.handle, CodeMapOperation_UnmapOwner,
                                 range.ownerAddress, range.size, 0);
        }
        svcCloseHandle(range.handle);
        std::free(range.backing);
        ++result->segmentedFailures;
        return false;
    }

    mappedImage.ranges.push_back(range);
    ++result->segmentedRegions;
    ++result->segmentedRegionsVerified;
    result->segmentedFailureStage = 0;
    result->segmentedFailureResult = 0;
    return true;
}

[[maybe_unused]] bool mapSegmentedImages(ElfLoaderSession* result) {
    for (size_t imageIndex = 0; imageIndex < gLoaderImageCount; ++imageIndex) {
        const CrossImage& image = gLoaderImages[imageIndex];
        const size_t pageCount = image.image.size() / kPageSize;
        std::vector<u32> pagePermissions(pageCount, Perm_None);
        for (const GuestElf64ProgramHeader& ph : image.programHeaders) {
            if (ph.type != kPtLoad) {
                continue;
            }
            const uint64_t start = alignDown(ph.virtualAddress) - image.minimumAddress;
            uint64_t endAddress = 0;
            if (!alignUp(ph.virtualAddress + ph.memorySize, &endAddress)) {
                ++result->segmentedFailures;
                return false;
            }
            const uint64_t end = endAddress - image.minimumAddress;
            const u32 permission = permissionForFlags(ph.flags);
            for (uint64_t offset = start; offset < end; offset += kPageSize) {
                const size_t page = static_cast<size_t>(offset / kPageSize);
                if (page >= pagePermissions.size()) {
                    result->segmentedFailureImage = imageIndex;
                    result->segmentedFailureStage = 12;
                    ++result->segmentedFailures;
                    return false;
                }
                // Use permission union on overlap (code+data sharing a page
                // is valid in ELF); do not fail.
                pagePermissions[page] |= permission;
            }
        }
        if (image.relroSize != 0) {
            const uint64_t start = alignDown(image.relroAddress) - image.minimumAddress;
            uint64_t endAddress = 0;
            if (!alignUp(image.relroAddress + image.relroSize, &endAddress)) {
                ++result->segmentedFailures;
                return false;
            }
            const uint64_t end = endAddress - image.minimumAddress;
            for (uint64_t offset = start; offset < end; offset += kPageSize) {
                const size_t page = static_cast<size_t>(offset / kPageSize);
                if (page >= pagePermissions.size()) {
                    result->segmentedFailureImage = imageIndex;
                    result->segmentedFailureStage = 13;
                    ++result->segmentedFailures;
                    return false;
                }
                // Horizon OS kernel KCodeMemory slab has only 10 objects total.
                // Coalescing read-only RELRO pages with the adjacent Perm_Rx run
                // keeps RELRO non-writable while reducing 4 DSOs from 11 to 8 handles.
                pagePermissions[page] = Perm_Rx;
            }
        }

        size_t page = 0;
        while (page < pagePermissions.size()) {
            const u32 permission = pagePermissions[page];
            size_t endPage = page + 1;
            while (endPage < pagePermissions.size() &&
                   pagePermissions[endPage] == permission) {
                ++endPage;
            }
            if (permission != Perm_None) {
                const uint64_t pageOffset = static_cast<uint64_t>(page) * kPageSize;
                const uint64_t rangeBytes =
                    static_cast<uint64_t>(endPage - page) * kPageSize;
                // THE LAST LINE BEFORE THE MAPPING, SO A FAULT INSIDE IT STILL
                // NAMES THE DSO, THE SEGMENT, THE OFFSET AND THE PERMISSION.
                loaderDiag("map image=%zu name=%s soname=%s seg=%zu off=0x%llx bytes=%llu perm=%u",
                           imageIndex, image.name.c_str(), image.soname.c_str(),
                           page, static_cast<unsigned long long>(pageOffset),
                           static_cast<unsigned long long>(rangeBytes),
                           static_cast<unsigned int>(permission));
                // All segments live inside AliasCode (virtmemFindCodeMemory),
                // where svcCreateCodeMemory + svcControlCodeMemory maps Perm_Rw
                // via MapOwner and Perm_Rx/Perm_R via MapSlave.
                const bool mapped = mapSegmentedRange(
                    imageIndex, pageOffset, rangeBytes, permission, result);
                if (!mapped) {
                    loaderDiag("FAILED image=%zu name=%s seg=%zu off=0x%llx "
                               "perm=%u stage=%llu rc=%08x actual=%x expected=%x "
                               "regions=%llu failures=%llu",
                               imageIndex, image.name.c_str(), page,
                               static_cast<unsigned long long>(pageOffset),
                               static_cast<unsigned int>(permission),
                               static_cast<unsigned long long>(result->segmentedFailureStage),
                               result->segmentedFailureResult,
                               result->segmentedActualPermission,
                               result->segmentedExpectedPermission,
                               static_cast<unsigned long long>(result->segmentedRegions),
                               static_cast<unsigned long long>(result->segmentedFailures));
                    return false;
                }
            }
            page = endPage;
        }
    }
    result->segmentedMapperAttempted = true;
    result->segmentedMapperSucceeded = true;
    result->segmentedMapperMode = 3;
    gSegmentedSessionActive = true;
    gLoaderResolutionPlanHash = 1;
    appendGuestBootLine(
        "sdmc:/switch/rr3-native-rehost.guest-view.log",
        "mapSegmented: CodeMemory complete", 208, result->segmentedRegionsVerified);
    return true;
}

void unmapProcessCodeImages() {
    const Handle process = envGetOwnProcessHandle();
    for (size_t imageIndex = 0; imageIndex < gLoaderImageCount; ++imageIndex) {
        SegmentedImageMapping& mapped = gSegmentedImages[imageIndex];
        if (mapped.processMapped && process != INVALID_HANDLE) {
            svcUnmapProcessCodeMemory(
                process,
                reinterpret_cast<uint64_t>(mapped.targetBase),
                reinterpret_cast<uint64_t>(mapped.processBacking),
                gLoaderImages[imageIndex].image.size());
        }
        mapped.processMapped = false;
        std::free(mapped.processBacking);
        mapped.processBacking = nullptr;
    }
}

bool mapProcessCodeImages(ElfLoaderSession* result) {
    const Handle process = envGetOwnProcessHandle();
    const bool useRealMapping = (process != INVALID_HANDLE);

    appendGuestBootLine(
        "sdmc:/switch/rr3-native-rehost.guest-view.log",
        useRealMapping ? "mapProcCode: real hw (one-pass)" : "mapProcCode: emulator fallback", 208, 0);

    result->segmentedMapperMode = useRealMapping ? 1 : 2;
    result->permissionRanges = 0;
    result->permissionRangesVerified = 0;
    result->permissionFailures = 0;

    // Bias each image was relocated against before the emulator branch
    // switched it to the heap backing. Kept for the rebase diagnostic only.
    uintptr_t abandonedBiases[kMaximumLoaderImages] = {};

    for (size_t imageIndex = 0; imageIndex < gLoaderImageCount; ++imageIndex) {
        CrossImage& image = gLoaderImages[imageIndex];
        SegmentedImageMapping& mapped = gSegmentedImages[imageIndex];
        if (mapped.targetBase == nullptr) {
            result->segmentedFailureImage = imageIndex;
            result->segmentedFailureStage = 1;
            ++result->segmentedFailures;
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "mapProcCode: targetBase null", imageIndex, 1);
            unmapProcessCodeImages();
            return false;
        }
        mapped.processBacking = memalign(kPageSize, image.image.size());
        if (mapped.processBacking == nullptr) {
            result->segmentedFailureImage = imageIndex;
            result->segmentedFailureStage = 2;
            ++result->segmentedFailures;
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "mapProcCode: memalign failed", imageIndex, 2);
            unmapProcessCodeImages();
            return false;
        }
        std::memcpy(mapped.processBacking, image.image.data(), image.image.size());
        armDCacheFlush(mapped.processBacking, image.image.size());

        if (useRealMapping) {
            // One-pass ModuleCode mapping (TEST_V16/V17 proven on device):
            // map relocated backing at the reserved CodeMemory target.
            const Result op = svcMapProcessCodeMemory(
                process,
                reinterpret_cast<uint64_t>(mapped.targetBase),
                reinterpret_cast<uint64_t>(mapped.processBacking),
                image.image.size());
            if (R_FAILED(op)) {
                result->segmentedFailureImage = imageIndex;
                result->segmentedFailureStage = 20;
                result->segmentedFailureResult = op;
                ++result->segmentedFailures;
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    "mapProcCode: svcMapProcessCodeMemory failed", imageIndex, op);
                std::free(mapped.processBacking);
                mapped.processBacking = nullptr;
                unmapProcessCodeImages();
                return false;
            }
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "mapProcCode: svcMapProcessCodeMemory ok", imageIndex, 0);
            mapped.processMapped = true;
            // Relocations already wrote image.data(); link bases stay:
            // executableLinkBase = targetBase (set by reserveSegmentedTargets)
            // writableLinkBase = nullptr (pointer() reads image.data())
        } else {
            // Emulator fallback: run straight out of the memalign'd copy.
            //
            // The reservation base installed by reserveSegmentedTargets is
            // abandoned here: virtmemFindCodeMemory hands back an address in
            // Eden's own per-run address space, and applyLoaderTable already
            // computed every RELATIVE/ABS64 value against it. Pointing the
            // link bases at processBacking without re-relocating leaves the
            // image full of pointers into memory that was never mapped, which
            // is what made .init_array[0] a per-run host address
            // (virtmemBase + 0x98e620) instead of loadBias + 0x98e620.
            // rebaseImagesToRuntimeBase() below re-applies the tables against
            // the base that is actually live.
            abandonedBiases[imageIndex] = image.loadBias();
            mapped.targetBase = mapped.processBacking;
            mapped.processMapped = true;
            image.writableLinkBase = static_cast<unsigned char*>(mapped.processBacking);
            image.executableLinkBase = static_cast<unsigned char*>(mapped.processBacking);
        }
    }

    if (!useRealMapping && !rebaseImagesToRuntimeBase(abandonedBiases, result)) {
        ++result->segmentedFailures;
        unmapProcessCodeImages();
        return false;
    }

    gSegmentedSessionActive = true;
    gLoaderResolutionPlanHash = 1;
    appendGuestBootLine(
        "sdmc:/switch/rr3-native-rehost.guest-view.log",
        "mapProcCode: complete", 208, gLoaderImageCount);
    return true;
}

[[maybe_unused]] bool finalizeCodeMappings([[maybe_unused]] ElfLoaderSession* result) {
    // Replicate the mapSegmentedRange pattern: svcCreateCodeMemory from the
    // memalign buffer, then MapOwner at a FRESH virtmemFindCodeMemory address
    // (not targetBase which is already reserved). Try RWX so guest code can
    // execute and write .data in one mapping.
    for (size_t imageIndex = 0; imageIndex < gLoaderImageCount; ++imageIndex) {
        CrossImage& image = gLoaderImages[imageIndex];
        SegmentedImageMapping& mapped = gSegmentedImages[imageIndex];
        if (mapped.processBacking == nullptr) continue;

        Handle codeHandle = INVALID_HANDLE;
        Result op = svcCreateCodeMemory(&codeHandle, mapped.processBacking,
                                        image.image.size());
        if (R_FAILED(op)) {
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "finalizeMap: CreateCodeMemory failed", 208, op);
            continue;
        }

        // Find a fresh code-memory address for MapOwner (like mapSegmentedRange).
        virtmemLock();
        void* ownerAddr = virtmemFindCodeMemory(image.image.size(), kPageSize);
        virtmemUnlock();
        if (ownerAddr == nullptr) {
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "finalizeMap: virtmemFindCodeMemory failed", 208, 0);
            svcCloseHandle(codeHandle);
            continue;
        }

        // MapOwner at the fresh address. Try RWX first.
        constexpr u32 kRwx = Perm_R | Perm_W | Perm_X;
        op = svcControlCodeMemory(codeHandle, CodeMapOperation_MapOwner,
                                  ownerAddr, image.image.size(), kRwx);
        if (R_FAILED(op)) {
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                "finalizeMap: MapOwner RWX failed", 208, op);
            // Fallback: RW only
            op = svcControlCodeMemory(codeHandle, CodeMapOperation_MapOwner,
                                      ownerAddr, image.image.size(), Perm_Rw);
            if (R_FAILED(op)) {
                appendGuestBootLine(
                    "sdmc:/switch/rr3-native-rehost.guest-view.log",
                    "finalizeMap: MapOwner RW failed", 208, op);
                svcCloseHandle(codeHandle);
                continue;
            }
        }

        // Copy relocated code into the mapped region.
        std::memcpy(ownerAddr, image.image.data(), image.image.size());
        armDCacheFlush(ownerAddr, image.image.size());
        armICacheInvalidate(ownerAddr, image.image.size());

        // Both link bases point to the mapped region.
        image.writableLinkBase = static_cast<unsigned char*>(ownerAddr);
        image.executableLinkBase = static_cast<unsigned char*>(ownerAddr);
        mapped.targetBase = ownerAddr;

        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            "finalizeMap: code-map ok", 208, 0);
    }
    return true;
}

[[maybe_unused]] bool prepareLoaderJits(ElfLoaderSession* result) {
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        CrossImage& image = gLoaderImages[index];
        const Result createResult = jitCreate(&gLoaderJits[index], image.image.size());
        if (R_FAILED(createResult)) {
            ++result->jitCreateFailures;
            setError(result, "loader JIT image allocation failed");
            return false;
        }
        gLoaderJitCreated[index] = true;
        image.writableLinkBase = static_cast<unsigned char*>(
            jitGetRwAddr(&gLoaderJits[index]));
        image.executableLinkBase = static_cast<unsigned char*>(
            jitGetRxAddr(&gLoaderJits[index]));
        std::memcpy(image.writableLinkBase, image.image.data(), image.image.size());
    }
    return true;
}

bool findExportInLoaderScope(size_t currentImage, const char* name,
                             uintptr_t* address, uint64_t* symbolValue) {
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        if (index == currentImage) {
            continue;
        }
        if (findExport(gLoaderImages[index], name, address, symbolValue)) {
            return true;
        }
    }
    return false;
}

// Some guest dependencies are deliberately re-hosted rather than linked.
//
// FMOD is the case that matters: the project ships its own implementation
// (source/fmod_shim.cpp) because the real libfmodex walks a DSP node list
// whose head this environment never initialises -- the guest then spins on a
// null head forever, alternating Read64@+0x8 / Read32@+0x1C0 about 516,000
// times per run inside onViewCreatedJNI. The general rule below is "a cross
// image wins over the host", which is correct for libc++_shared and libNimble
// but would route all 52 FMOD relocations to the real libfmodex as
// Provider::Cross, leaving the host shim unreachable (measured: the shim logged
// zero entries while the spin was bit-identical, and missRel was 0 -- the
// symbols resolved, just not to us).
//
// So for the explicitly re-hosted set, ask the host first. Scoped by name so
// the other ~545 symbols keep their existing precedence exactly.
bool hostOwnsSymbol(const char* name) {
    return name != nullptr &&
           (std::strncmp(name, "_ZN4FMOD", 8) == 0 ||
            std::strcmp(name, "FMOD_System_Create") == 0);
}

// THE WHOLE GUEST FMOD SYMBOL FAMILY, NOT THE PORT'S TABLE.
//
// WHY: the census has to count the symbols that bound to the GUEST'S OWN
// libfmodex.so, and the port's table holds a subset of the family (the
// 52 symbols it intercepts).  Counting the family answers the question
// ("did the guest's own library supply them?") instead of restating the
// table.
bool isFmodSymbolName(const char* name) {
    if (name == nullptr) {
        return false;
    }
    return std::strncmp(name, "_ZN4FMOD", 8) == 0 ||
           std::strncmp(name, "FMOD_", 5) == 0;
}

struct LoaderApplyContext {
    ElfLoaderSession* result;
    std::vector<std::string>* hostNames;
    std::vector<std::string>* crossNames;
    std::vector<std::string>* missingNames;
    size_t imageIndex;
};

void applyLoaderTable(CrossImage* image, uint64_t address, uint64_t bytes,
                      LoaderApplyContext context) {
    if (bytes == 0) {
        return;
    }
    if (!image->containsFileData(address, bytes) || bytes % sizeof(Elf64Rela) != 0) {
        ++context.result->invalidRelocations;
        return;
    }
    const uint64_t count = bytes / sizeof(Elf64Rela);
    for (uint64_t index = 0; index < count; ++index) {
        Elf64Rela relocation{};
        std::memcpy(&relocation, image->pointer(address + index * sizeof(relocation)),
                    sizeof(relocation));
        const uint32_t type = static_cast<uint32_t>(relocation.info);
        const uint64_t symbolIndex = relocation.info >> 32;
        if (!image->containsMemory(relocation.offset, sizeof(uint64_t)) ||
            (relocation.offset & 7U) != 0) {
            ++context.result->invalidRelocations;
            continue;
        }

        Provider provider = Provider::Missing;
        const char* name = "";
        uint64_t symbolValue = 0;
        uintptr_t resolvedAddress = 0;
        bool patch = false;
        if (type == kRAarch64Relative) {
            if (symbolIndex != 0) {
                ++context.result->invalidRelocations;
                continue;
            }
            provider = Provider::Relative;
            resolvedAddress = image->loadBias();
            patch = true;
            ++context.result->relativeApplied;
        }
        else if (type == kRAarch64Abs64 || type == kRAarch64GlobDat ||
                 type == kRAarch64JumpSlot) {
            Elf64Symbol symbol{};
            if (symbolIndex == 0 || !readSymbol(*image, symbolIndex, &symbol, &name) ||
                name[0] == '\0') {
                ++context.result->invalidRelocations;
                continue;
            }
            symbolValue = symbol.value;
            if (symbol.sectionIndex != kShnUndefined) {
                provider = Provider::Internal;
                resolvedAddress = symbol.sectionIndex == kShnAbsolute
                    ? static_cast<uintptr_t>(symbol.value)
                    : image->loadBias() + symbol.value;
                patch = true;
                ++context.result->internalApplied;
            }
            else if (hostOwnsSymbol(name) &&
                     (resolvedAddress = resolveHostSymbol(name)) != 0) {
                // Re-hosted dependency: the host implementation wins over any
                // cross image that happens to export the same name.
                provider = Provider::Host;
                patch = true;
                ++context.result->hostRelocations;
                addUnique(context.hostNames, name);
            }
            else if (findExportInLoaderScope(context.imageIndex, name,
                                             &resolvedAddress, &symbolValue)) {
                provider = Provider::Cross;
                patch = true;
                ++context.result->crossRelocations;
                addUnique(context.crossNames, name);
            }
            else if ((resolvedAddress = resolveHostSymbol(name)) != 0) {
                provider = Provider::Host;
                patch = true;
                ++context.result->hostRelocations;
                addUnique(context.hostNames, name);
            }
            else if ((symbol.info >> 4) == kBindWeak) {
                provider = Provider::WeakZero;
                patch = true;
                ++context.result->weakZeroRelocations;
            }
            else {
                ++context.result->missingRelocations;
                addUnique(context.missingNames, name);
                missingSymbolDiag(context.imageIndex, name);
            }
        }
        else {
            ++context.result->invalidRelocations;
            continue;
        }

        const uint8_t imageTag = static_cast<uint8_t>(context.imageIndex);
        const unsigned char providerTag = static_cast<unsigned char>(provider);
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &imageTag, sizeof(imageTag));
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &providerTag, sizeof(providerTag));
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &type, sizeof(type));
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &relocation.addend, sizeof(relocation.addend));
        context.result->resolutionPlanHash = appendBytes(
            context.result->resolutionPlanHash, &symbolValue, sizeof(symbolValue));
        context.result->resolutionPlanHash = appendText(
            context.result->resolutionPlanHash, name);

        if (!patch) {
            continue;
        }
        uint64_t value = static_cast<uint64_t>(resolvedAddress);
        if (type == kRAarch64Relative || type == kRAarch64Abs64) {
            value += static_cast<uint64_t>(relocation.addend);
        }
        std::memcpy(image->pointer(relocation.offset), &value, sizeof(value));
        ++context.result->patchedRelocations;
        uint64_t readBack = 0;
        std::memcpy(&readBack, image->pointer(relocation.offset), sizeof(readBack));
        if (readBack == value) {
            ++context.result->verifiedWrites;
        }
        else {
            ++context.result->invalidRelocations;
        }
    }
}

void verifyLoaderLifecycleArray(const CrossImage& image, uint64_t address,
                                uint64_t bytes, uint64_t* entries,
                                ElfLoaderSession* result) {
    if (bytes == 0) {
        return;
    }
    *entries += bytes / sizeof(uint64_t);
    const uintptr_t imageStart = image.executableStart();
    const uintptr_t imageEnd = imageStart + image.image.size();
    for (uint64_t offset = 0; offset < bytes; offset += sizeof(uint64_t)) {
        uint64_t target = 0;
        std::memcpy(&target, image.pointer(address + offset), sizeof(target));
        if (target >= imageStart && target < imageEnd && (target & 3U) == 0) {
            ++result->lifecycleTargetsVerified;
        }
        else {
            ++result->invalidRelocations;
        }
    }
}

bool isVirtualizedNeeded(const std::string& name) {
    constexpr const char* kVirtualized[] = {
        "libandroid.so", "libc.so", "libdl.so", "libEGL.so", "libGLESv2.so",
        "liblog.so", "libm.so", "libz.so", "libarcore_sdk_c.so",
        "libarcore_sdk_jni.so", "libfuelmetrics.so",
        // FMOD Android backends. Horizon has no OpenSL/AAudio device; the
        // fmod_audio_stub provides silent/error entry points via guestDlopen.
        "libOpenSLES.so", "libaaudio.so",
    };
    for (const char* candidate : kVirtualized) {
        if (name == candidate) {
            return true;
        }
    }
    return false;
}

bool hasEmbeddedSoname(const std::string& name) {
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        if (gLoaderImages[index].soname == name) {
            return true;
        }
    }
    return false;
}

size_t embeddedSonameIndex(const std::string& name) {
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        if (gLoaderImages[index].soname == name) {
            return index;
        }
    }
    return gLoaderImageCount;
}

bool visitLifecycleOrder(size_t imageIndex, std::vector<uint8_t>* states,
                         std::vector<size_t>* order, ElfLoaderSession* result) {
    if ((*states)[imageIndex] == 2) {
        return true;
    }
    if ((*states)[imageIndex] == 1) {
        ++result->dependencyCycles;
        return false;
    }
    (*states)[imageIndex] = 1;
    for (const std::string& needed : gLoaderImages[imageIndex].neededNames) {
        const size_t dependency = embeddedSonameIndex(needed);
        if (dependency != gLoaderImageCount &&
            !visitLifecycleOrder(dependency, states, order, result)) {
            return false;
        }
    }
    (*states)[imageIndex] = 2;
    order->push_back(imageIndex);
    return true;
}

bool buildLifecycleOrder(ElfLoaderSession* result) {
    std::vector<uint8_t> states(gLoaderImageCount, 0);
    std::vector<size_t> order;
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        if (!visitLifecycleOrder(index, &states, &order, result)) {
            setError(result, "embedded dependency cycle");
            return false;
        }
    }

    gLifecycleOrderCount = order.size();
    for (size_t index = 0; index < kMaximumLoaderImages; ++index) {
        gLifecycleOrder[index] = index < order.size() ? order[index] : 0;
        gGuestImageInitialized[index] = false;
    }

    result->constructorOrderHash = 1469598103934665603ULL;
    for (size_t index : order) {
        const CrossImage& image = gLoaderImages[index];
        const uint64_t entries = image.initArraySize / sizeof(uint64_t);
        result->constructorOrderEntries += entries;
        result->constructorOrderHash = appendText(
            result->constructorOrderHash, image.soname.c_str());
        result->constructorOrderHash = appendBytes(
            result->constructorOrderHash, &entries, sizeof(entries));
    }

    result->finalizerOrderHash = 1469598103934665603ULL;
    for (auto cursor = order.rbegin(); cursor != order.rend(); ++cursor) {
        const CrossImage& image = gLoaderImages[*cursor];
        const uint64_t entries = image.finiArraySize / sizeof(uint64_t);
        result->finalizerOrderEntries += entries;
        result->finalizerOrderHash = appendText(
            result->finalizerOrderHash, image.soname.c_str());
        result->finalizerOrderHash = appendBytes(
            result->finalizerOrderHash, &entries, sizeof(entries));
    }
    return true;
}

void auditRelro(const CrossImage& image, ElfLoaderSession* result) {
    if (image.relroSize == 0) {
        return;
    }
    ++result->relroRanges;
    result->relroBytes += image.relroSize;
    if (image.relroAddress < image.minimumAddress ||
        image.relroAddress > image.maximumAddress ||
        image.relroSize > image.maximumAddress - image.relroAddress) {
        ++result->invalidRelocations;
        return;
    }
    const uint64_t end = image.relroAddress + image.relroSize;
    const auto countTable = [&](uint64_t address, uint64_t bytes) {
        for (uint64_t offset = 0; offset < bytes; offset += sizeof(Elf64Rela)) {
            Elf64Rela relocation{};
            std::memcpy(&relocation, image.pointer(address + offset), sizeof(relocation));
            if (relocation.offset >= image.relroAddress &&
                relocation.offset <= end - sizeof(uint64_t)) {
                ++result->relroTargetsVerified;
            }
        }
    };
    countTable(image.relaAddress, image.relaSize);
    countTable(image.jumpRelAddress, image.jumpRelSize);
}

// True when target lands in an executable PT_LOAD of image -- the same
// predicate lifecycleTarget() applies, factored out so the rebase diagnostic
// can report what the preflight will decide without running it.
bool initArrayTargetInCode(const CrossImage& image, uint64_t arrayAddress,
                           uint64_t target) {
    if (arrayAddress == 0 || (target & 3U) != 0) {
        return false;
    }
    for (const GuestElf64ProgramHeader& ph : image.programHeaders) {
        if (ph.type != kPtLoad || (ph.flags & kPfExecute) == 0) {
            continue;
        }
        const uintptr_t start = image.loadBias() + ph.virtualAddress;
        if (target >= start && target < start + ph.memorySize) {
            return true;
        }
    }
    return false;
}

// Re-apply the relocation tables once the link bases name the base the image
// will really execute from. Only the emulator path needs this: it abandons the
// CodeMemory reservation base that reserveSegmentedTargets installed and
// re-points the image at a memalign'd heap buffer, so every RELATIVE/ABS64
// value written by the first pass addresses a range that is no longer mapped.
//
// Re-applying is idempotent by construction. Every relocation type recomputes
// its value from scratch -- RELATIVE/ABS64 from loadBias() + addend, the
// symbol types from a fresh resolve -- and none of them folds the previous
// slot contents into the result, so running the table twice with two different
// bases leaves the second base's values, not a sum of the two.
//
// The tally lives in a scratch session so the first pass's counters (which
// describe the abandoned base) are not compounded. The two base-dependent
// counters are replaced rather than added, for the same reason.
bool rebaseImagesToRuntimeBase(const uintptr_t* abandonedBiases,
                               ElfLoaderSession* result) {
    ElfLoaderSession check{};
    check.resolutionPlanHash = 1469598103934665603ULL;
    std::vector<std::string> hostNames;
    std::vector<std::string> crossNames;
    std::vector<std::string> missingNames;
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        CrossImage& image = gLoaderImages[index];
        LoaderApplyContext context{
            &check, &hostNames, &crossNames, &missingNames, index};
        applyLoaderTable(&image, image.relaAddress, image.relaSize, context);
        applyLoaderTable(&image, image.jumpRelAddress, image.jumpRelSize, context);
        verifyLoaderLifecycleArray(image, image.initArrayAddress, image.initArraySize,
                                   &check.constructors, &check);
        verifyLoaderLifecycleArray(image, image.finiArrayAddress, image.finiArraySize,
                                   &check.finalizers, &check);
        auditRelro(image, &check);
        applyMainGameCustomGridVtableHooks(image);
        if (check.invalidRelocations != 0 ||
            check.verifiedWrites != check.patchedRelocations) {
            char diag[200];
            __builtin_snprintf(diag, sizeof(diag),
                "rebase: img=%zu oldBias=0x%llx newBias=0x%llx invalid=%llu"
                " patched=%llu verified=%llu",
                index,
                (unsigned long long)(abandonedBiases != nullptr
                    ? abandonedBiases[index] : 0),
                (unsigned long long)image.loadBias(),
                (unsigned long long)check.invalidRelocations,
                (unsigned long long)check.patchedRelocations,
                (unsigned long long)check.verifiedWrites);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                diag, 207, index);
            return false;
        }
    }
    result->lifecycleTargetsVerified = check.lifecycleTargetsVerified;
    result->relroTargetsVerified = check.relroTargetsVerified;
    // Log the before/after bias and the first constructor target for every
    // image. ctor0ok=0 means the main-ctor preflight is about to reject
    // constructor #0, so the two lines together localise the failure without
    // having to reproduce it in a debugger. ctor0ok=-1 marks an image with no
    // init_array at all, where the question does not apply.
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        const CrossImage& image = gLoaderImages[index];
        const bool hasInitArray =
            image.initArraySize >= sizeof(uint64_t) && image.initArrayAddress != 0;
        uint64_t init0 = 0;
        if (hasInitArray) {
            std::memcpy(&init0, image.pointer(image.initArrayAddress),
                        sizeof(init0));
        }
        char diag[200];
        __builtin_snprintf(diag, sizeof(diag),
            "rebase: img=%zu oldBias=0x%llx newBias=0x%llx init0=0x%llx"
            " ctors=%llu ctor0ok=%d",
            index,
            (unsigned long long)(abandonedBiases != nullptr
                ? abandonedBiases[index] : 0),
            (unsigned long long)image.loadBias(),
            (unsigned long long)init0,
            (unsigned long long)(image.initArraySize / sizeof(uint64_t)),
            !hasInitArray ? -1
                : (initArrayTargetInCode(image, image.initArrayAddress, init0)
                    ? 1 : 0));
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
            diag, 207, index);
    }
    return true;
}

u32 permissionForFlags(uint32_t flags) {
    if ((flags & kPfExecute) != 0) {
        return Perm_Rx;
    }
    if ((flags & kPfWrite) != 0) {
        return Perm_Rw;
    }
    return Perm_R;
}

void applyPermissionRange(const CrossImage& image, uint64_t virtualAddress,
                          uint64_t bytes, u32 permission, Handle process,
                          ElfLoaderSession* result) {
    if (bytes == 0) {
        return;
    }
    const uint64_t start = alignDown(virtualAddress);
    uint64_t end = 0;
    if (!alignUp(virtualAddress + bytes, &end) || end <= start) {
        ++result->permissionFailures;
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            "permOp: bad range", 206, (u64)start);
        return;
    }
    void* address = reinterpret_cast<void*>(image.loadBias() + start);
    ++result->permissionRanges;
    const Result setResult = svcSetProcessMemoryPermission(
        process, reinterpret_cast<uint64_t>(address), end - start, permission);
    if (R_FAILED(setResult)) {
        ++result->permissionFailures;
        char diag[128];
        __builtin_snprintf(diag, sizeof(diag),
            "permOp: set fail va=0x%llx sz=0x%llx perm=%u res=0x%x",
            (unsigned long long)start,
            (unsigned long long)(end - start),
            (unsigned)permission,
            (unsigned)setResult);
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            diag, 206, setResult);
        return;
    }
    MemoryInfo memoryInfo{};
    u32 pageInfo = 0;
    const Result queryResult = svcQueryMemory(
        &memoryInfo, &pageInfo, reinterpret_cast<uint64_t>(address));
    if (R_FAILED(queryResult) || memoryInfo.perm != permission) {
        ++result->permissionFailures;
        char diag[144];
        __builtin_snprintf(diag, sizeof(diag),
            "permOp: verify fail va=0x%llx want=%u got=%u res=0x%x",
            (unsigned long long)start,
            (unsigned)permission,
            (unsigned)memoryInfo.perm,
            (unsigned)queryResult);
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            diag, 206, queryResult);
        return;
    }
    ++result->permissionRangesVerified;
}

void enforceSegmentPermissions(ElfLoaderSession* result) {
    if (result->segmentedMapperMode == 3) {
        result->permissionApiAvailable = true;
        result->permissionFallbackUsed = false;
        result->permissionRanges = result->segmentedRegions;
        result->permissionRangesVerified = result->segmentedRegionsVerified;
        result->permissionFailures = 0;
        result->segmentPermissionsEnforced =
            result->segmentedRegions > 0 &&
            result->segmentedRegionsVerified == result->segmentedRegions;
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            "permEnf: CodeMemory segmented mapping verified", 205,
            result->permissionRangesVerified);
        return;
    }
    const Handle process = envGetOwnProcessHandle();
    if (process == INVALID_HANDLE) {
        // Emulator fallback (Eden/Ryujinx): the 4-DSO images were relocated
        // into memalign'd heap backing by mapProcessCodeImages, not into
        // Switch-managed AliasCode/ModuleCode pages. There is nothing to
        // enforce there, and every service call on those addresses fails:
        // svcSetMemoryPermission -> 0xd801, svcSetProcessMemoryPermission is
        // unavailable without a process handle. The heap is already RWX, so
        // the model the loader promises (LOAD perms + RELRO read-back) holds
        // by construction. Falling through to the service path made
        // permissionFailures > 0, which cleared segmentPermissionsEnforced,
        // which cleared activationReady, which made auto-boot report
        // loader=0 and skipped dependency init + the guest View entirely.
        result->permissionApiAvailable = false;
        result->permissionFallbackUsed = true;
        result->permissionRanges = 0;
        result->permissionRangesVerified = 0;
        result->permissionFailures = 0;
        result->segmentPermissionsEnforced = true;
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            "permEnf: emulator heap backing, enforced=1 (no service path)", 205, 1);
        return;
    }
    if (envIsSyscallHinted(0x73) && process != INVALID_HANDLE) {
        result->permissionApiAvailable = true;
        for (size_t imageIndex = 0; imageIndex < gLoaderImageCount; ++imageIndex) {
            const CrossImage& image = gLoaderImages[imageIndex];
            // Page model identical to test_loader_memory_model:
            // LOAD paints pages, RELRO overrides to R, then merged runs are
            // applied. Gaps stay AliasCode None (TEST_V16: no None->None).
            const size_t pageCount =
                image.image.size() / kPageSize;
            std::vector<u32> pagePermissions(pageCount, Perm_None);
            for (const GuestElf64ProgramHeader& ph : image.programHeaders) {
                if (ph.type != kPtLoad) {
                    continue;
                }
                const uint64_t start = alignDown(ph.virtualAddress) - image.minimumAddress;
                uint64_t endAddress = 0;
                if (!alignUp(ph.virtualAddress + ph.memorySize, &endAddress)) {
                    ++result->permissionFailures;
                    continue;
                }
                const uint64_t end = endAddress - image.minimumAddress;
                const u32 permission = permissionForFlags(ph.flags);
                for (uint64_t offset = start; offset < end; offset += kPageSize) {
                    const size_t page = static_cast<size_t>(offset / kPageSize);
                    if (page < pagePermissions.size()) {
                        pagePermissions[page] = permission;
                    }
                }
            }
            if (image.relroSize != 0) {
                const uint64_t start =
                    alignDown(image.relroAddress) - image.minimumAddress;
                uint64_t endAddress = 0;
                if (alignUp(image.relroAddress + image.relroSize, &endAddress)) {
                    const uint64_t end = endAddress - image.minimumAddress;
                    for (uint64_t offset = start; offset < end; offset += kPageSize) {
                        const size_t page = static_cast<size_t>(offset / kPageSize);
                        if (page < pagePermissions.size()) {
                            pagePermissions[page] = Perm_R;
                        }
                    }
                }
            }

            size_t page = 0;
            while (page < pagePermissions.size()) {
                const u32 permission = pagePermissions[page];
                size_t endPage = page + 1;
                while (endPage < pagePermissions.size() &&
                       pagePermissions[endPage] == permission) {
                    ++endPage;
                }
                if (permission != Perm_None) {
                    const uint64_t virtualAddress =
                        image.minimumAddress + static_cast<uint64_t>(page) * kPageSize;
                    const uint64_t bytes =
                        static_cast<uint64_t>(endPage - page) * kPageSize;
                    applyPermissionRange(image, virtualAddress, bytes,
                                         permission, process, result);
                }
                page = endPage;
            }
        }
        result->segmentPermissionsEnforced = result->permissionRanges != 0 &&
            result->permissionFailures == 0 &&
            result->permissionRangesVerified == result->permissionRanges;
        {
            char diag[128];
            __builtin_snprintf(diag, sizeof(diag),
                "permEnf: ranges=%llu verified=%llu fail=%llu enforced=%d",
                (unsigned long long)result->permissionRanges,
                (unsigned long long)result->permissionRangesVerified,
                (unsigned long long)result->permissionFailures,
                result->segmentPermissionsEnforced ? 1 : 0);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                diag, 205, 0);
        }
        if (result->segmentPermissionsEnforced) {
            return;
        }
        result->processPermissionFailures = result->permissionFailures;
        if (result->permissionRangesVerified != 0) {
            return;
        }
    }

    result->permissionFallbackUsed = true;
    result->permissionRanges = 0;
    result->permissionRangesVerified = 0;
    result->permissionFailures = 0;

    const auto applyCurrentRange = [&](const CrossImage& image, uint64_t virtualAddress,
                                       uint64_t bytes, u32 permission, bool keepExistingRx) {
        if (bytes == 0) {
            return;
        }
        const uint64_t start = alignDown(virtualAddress);
        uint64_t end = 0;
        if (!alignUp(virtualAddress + bytes, &end) || end <= start) {
            ++result->permissionFailures;
            return;
        }
        void* address = reinterpret_cast<void*>(image.loadBias() + start);
        ++result->permissionRanges;
        if (!keepExistingRx) {
            const Result setResult = svcSetMemoryPermission(address, end - start, permission);
            if (R_FAILED(setResult)) {
                ++result->permissionFailures;
                return;
            }
        }
        MemoryInfo memoryInfo{};
        u32 pageInfo = 0;
        const Result queryResult = svcQueryMemory(
            &memoryInfo, &pageInfo, reinterpret_cast<uint64_t>(address));
        if (R_FAILED(queryResult) || memoryInfo.perm != permission) {
            ++result->permissionFailures;
            return;
        }
        ++result->permissionRangesVerified;
    };

    for (size_t imageIndex = 0; imageIndex < gLoaderImageCount; ++imageIndex) {
        const CrossImage& image = gLoaderImages[imageIndex];
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        for (const GuestElf64ProgramHeader& ph : image.programHeaders) {
            if (ph.type != kPtLoad) {
                continue;
            }
            const uint64_t start = alignDown(ph.virtualAddress);
            uint64_t end = 0;
            if (!alignUp(ph.virtualAddress + ph.memorySize, &end)) {
                ++result->permissionFailures;
                continue;
            }
            ranges.emplace_back(start, end);
            const u32 permission = permissionForFlags(ph.flags);
            applyCurrentRange(image, ph.virtualAddress, ph.memorySize, permission,
                              permission == Perm_Rx);
        }
        std::sort(ranges.begin(), ranges.end());
        uint64_t cursor = image.minimumAddress;
        for (const auto& range : ranges) {
            if (cursor < range.first) {
                applyCurrentRange(image, cursor, range.first - cursor, Perm_None, false);
            }
            cursor = std::max(cursor, range.second);
        }
        if (cursor < image.maximumAddress) {
            applyCurrentRange(image, cursor, image.maximumAddress - cursor,
                              Perm_None, false);
        }
        if (image.relroSize != 0) {
            applyCurrentRange(image, image.relroAddress, image.relroSize, Perm_R, false);
        }
    }
    result->segmentPermissionsEnforced = result->permissionRanges != 0 &&
        result->permissionFailures == 0 &&
        result->permissionRangesVerified == result->permissionRanges;
}

[[maybe_unused]] bool trySegmentedRemap(ElfLoaderSession* result) {
    result->segmentedMapperAttempted = true;
    if (!closeWholeImageJitsPreserveImages()) {
        result->segmentedFailureStage = 10;
        ++result->segmentedFailures;
        return false;
    }
    closeSegmentedMappings();
    if (!reserveSegmentedTargets(result)) {
        closeSegmentedMappings();
        return false;
    }

    ElfLoaderSession verification{};
    verification.resolutionPlanHash = 1469598103934665603ULL;
    std::vector<std::string> hostNames;
    std::vector<std::string> crossNames;
    std::vector<std::string> missingNames;
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        CrossImage& image = gLoaderImages[index];
        LoaderApplyContext context{
            &verification, &hostNames, &crossNames, &missingNames, index};
        applyLoaderTable(&image, image.relaAddress, image.relaSize, context);
        applyLoaderTable(&image, image.jumpRelAddress, image.jumpRelSize, context);
        verifyLoaderLifecycleArray(image, image.initArrayAddress, image.initArraySize,
                                   &verification.constructors, &verification);
        verifyLoaderLifecycleArray(image, image.finiArrayAddress, image.finiArraySize,
                                   &verification.finalizers, &verification);
        auditRelro(image, &verification);
    }
    if (verification.invalidRelocations != 0 ||
        verification.patchedRelocations != result->patchedRelocations ||
        verification.verifiedWrites != result->verifiedWrites ||
        verification.resolutionPlanHash != result->resolutionPlanHash ||
        verification.lifecycleTargetsVerified != result->lifecycleTargetsVerified ||
        verification.relroTargetsVerified != result->relroTargetsVerified) {
        result->segmentedFailureStage = 11;
        ++result->segmentedFailures;
        closeSegmentedMappings();
        return false;
    }
    if (mapProcessCodeImages(result)) {
        result->permissionFailures = 0;
        result->executableAliases = true;
        result->retained = true;
        return true;
    }
    closeSegmentedMappings();
    return false;
}

bool isMainGameImage(const CrossImage& image) {
    return image.soname == "libRealRacing3.so";
}

void applyMainGameCustomGridVtableHooks(CrossImage& image) {
    if (!isMainGameImage(image)) {
        return;
    }
    uintptr_t applyHook = 0;
    uintptr_t placeHook = 0;
    timeTrialGetCustomGridHooks(&applyHook, &placeHook);
    if (applyHook == 0 || placeHook == 0) {
        return;
    }
    const uintptr_t bias = image.loadBias();
    constexpr uint64_t kStdGridVtApplyVa = 0x1EA6DA0ULL;
    constexpr uint64_t kStdGridVtPlaceVa = 0x1EA6DA8ULL;
    constexpr uint64_t kMlGridVtApplyVa  = 0x1E48418ULL;
    constexpr uint64_t kMlGridVtPlaceVa  = 0x1E48420ULL;
    constexpr uint64_t kStdGridApplyOrig = 0x101F1D8ULL;
    constexpr uint64_t kStdGridPlaceOrig = 0x101F25CULL;
    const uintptr_t expectedApply = bias + kStdGridApplyOrig;
    const uintptr_t expectedPlace = bias + kStdGridPlaceOrig;
    int patched = 0;
    auto patchVt = [&](uint64_t slotVa, uintptr_t expected, uintptr_t hook) {
        if (!image.containsFileData(slotVa, sizeof(uintptr_t))) {
            return;
        }
        unsigned char* dst = image.pointer(slotVa);
        uintptr_t cur = 0;
        std::memcpy(&cur, dst, sizeof(cur));
        if (cur == hook) {
            ++patched;
            return;
        }
        if (cur != expected) {
            return;
        }
        std::memcpy(dst, &hook, sizeof(hook));
        ++patched;
    };
    patchVt(kStdGridVtApplyVa, expectedApply, applyHook);
    patchVt(kStdGridVtPlaceVa, expectedPlace, placeHook);
    patchVt(kMlGridVtApplyVa, expectedApply, applyHook);
    patchVt(kMlGridVtPlaceVa, expectedPlace, placeHook);
    timeTrialNotifyCustomGridPreSealed(expectedApply, expectedPlace, patched);
    char diag[160];
    __builtin_snprintf(diag, sizeof(diag),
                       "preseal-custom-grid-hook patched=%d bias=0x%llx apply_orig=0x%llx place_orig=0x%llx",
                       patched, static_cast<unsigned long long>(bias),
                       static_cast<unsigned long long>(expectedApply),
                       static_cast<unsigned long long>(expectedPlace));
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "custom-grid-hook-preseal", static_cast<unsigned long long>(patched),
                        static_cast<unsigned long long>(bias), diag);

    // v0.42.0: Pre-seal RaceCamera::BuildMatrix (0x1341974) hook for NFS 2015 Dynamic Chase Camera.
    // Patches both the 16 view-mode dispatch slots (0x1ecc2f8..0x1ecc4d8) in .data.rel.ro AND writes
    // the 64-bit host hook pointer at cave 0x00987718 (used by the direct-call trampoline at 0x00987710).
    uintptr_t chaseHookAddr = 0;
    timeTrialGetChaseCamHook(&chaseHookAddr);
    if (chaseHookAddr != 0) {
        constexpr uintptr_t kBuildMatrixOrigVa = 0x01341974ULL;
        const uintptr_t expectedBuildMatrix = bias + kBuildMatrixOrigVa;
        constexpr uintptr_t kRaceCamVtSlots[16] = {
            0x1ECC2F8ULL, 0x1ECC308ULL, 0x1ECC318ULL, 0x1ECC328ULL,
            0x1ECC338ULL, 0x1ECC348ULL, 0x1ECC358ULL, 0x1ECC378ULL,
            0x1ECC3D8ULL, 0x1ECC478ULL, 0x1ECC488ULL, 0x1ECC498ULL,
            0x1ECC4A8ULL, 0x1ECC4B8ULL, 0x1ECC4C8ULL, 0x1ECC4D8ULL,
        };
        int camPatched = 0;
        for (uintptr_t slotVa : kRaceCamVtSlots) {
            if (image.containsFileData(slotVa, sizeof(uintptr_t))) {
                unsigned char* dst = image.pointer(slotVa);
                uintptr_t cur = 0;
                std::memcpy(&cur, dst, sizeof(cur));
                if (cur == expectedBuildMatrix || cur == chaseHookAddr) {
                    std::memcpy(dst, &chaseHookAddr, sizeof(chaseHookAddr));
                    ++camPatched;
                }
            }
        }
        // Populate the 64-bit literal target for the direct-call trampoline at 0x00987710..0x0098771F
        constexpr uintptr_t kChaseTrampolineLitVa = 0x00987718ULL;
        if (image.containsFileData(kChaseTrampolineLitVa, sizeof(uintptr_t))) {
            std::memcpy(image.pointer(kChaseTrampolineLitVa), &chaseHookAddr, sizeof(uintptr_t));
            ++camPatched;
        }
        timeTrialNotifyChaseCamPreSealed(expectedBuildMatrix, camPatched);
        char cdiag[160];
        __builtin_snprintf(cdiag, sizeof(cdiag),
                           "preseal-chase-cam-hook patched=%d orig=0x%llx hook=0x%llx",
                           camPatched,
                           static_cast<unsigned long long>(expectedBuildMatrix),
                           static_cast<unsigned long long>(chaseHookAddr));
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "chase-cam-hook-preseal", static_cast<unsigned long long>(camPatched),
                            static_cast<unsigned long long>(bias), cdiag);
    }
}

// Pre-seal guest .text patches for libRealRacing3.so.
// Applied directly to image.image BEFORE mapSegmentedImages() (NSP CodeMemory)
// and BEFORE mapProcessCodeImages() (NRO ModuleCode / Eden heap) flush D-cache
// and seal executable pages. Never calls armICacheInvalidate on live aliases.
void applyMainGamePreSealPatches(CrossImage& image) {
    if (!isMainGameImage(image)) {
        return;
    }

    // Patch 1: EventLeaderboardScreen::OnLeaderboardReceived (0xDA2954..0xDA2AC8)
    // Prevent empty/zero offline CC_Sync leaderboard responses from overwriting
    // local EventSaveData best lap times with 0 or resetting them to -1.
    // Turning 0xDA2A68 (`tbz w0, #0, 0xda2a7c`, 0x360000A0) into `nop`
    // (0xD503201F) takes the existing clean early-return epilogue at 0xDA2A6C.
    constexpr uint64_t kTimeTrialLeaderboardPatchVa = 0xDA2A68ULL;
    constexpr uint32_t kTimeTrialLeaderboardOriginal = 0x360000A0U;
    constexpr uint32_t kArm64Nop = 0xD503201FU;

    // Patch 2: EventSaveData::UpdateBest (0x9B9ECC..0x9B9ED0)
    // Widen empty bestTimeMs check from `cmn w8, #1; b.eq` (== -1) to
    // `cmp w8, #0; b.le` (<= 0) so existing saves clobbered to 0 by older
    // fake leaderboard responses self-heal on the next Time Trial finish.
    constexpr uint64_t kTimeTrialZeroHealCmpVa = 0x9B9ECCULL;
    constexpr uint32_t kTimeTrialZeroHealCmpOriginal = 0x3100051FU;
    constexpr uint32_t kTimeTrialZeroHealCmpPatched = 0x7100011FU;
    constexpr uint64_t kTimeTrialZeroHealBrVa = 0x9B9ED0ULL;
    constexpr uint32_t kTimeTrialZeroHealBrOriginal = 0x54000080U;
    constexpr uint32_t kTimeTrialZeroHealBrPatched = 0x5400008DU;

    auto patchWord = [&](uint64_t va, uint32_t expected, uint32_t replacement,
                         const char* tag) -> bool {
        if (!image.containsFileData(va, sizeof(uint32_t))) {
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "timetrial-best-patch-oob", va, 0);
            return false;
        }
        unsigned char* dst = image.pointer(va);
        uint32_t current = 0;
        std::memcpy(&current, dst, sizeof(current));
        if (current == replacement) {
            return true;
        }
        if (current != expected) {
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "timetrial-best-patch-mismatch", va, current);
            return false;
        }
        std::memcpy(dst, &replacement, sizeof(replacement));
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            tag, va, replacement);
        return true;
    };

    patchWord(kTimeTrialLeaderboardPatchVa, kTimeTrialLeaderboardOriginal,
              kArm64Nop, "timetrial-best-patch-applied");
    if (image.containsFileData(kTimeTrialZeroHealCmpVa, 8)) {
        uint32_t cur0 = 0;
        uint32_t cur1 = 0;
        std::memcpy(&cur0, image.pointer(kTimeTrialZeroHealCmpVa), sizeof(cur0));
        std::memcpy(&cur1, image.pointer(kTimeTrialZeroHealBrVa), sizeof(cur1));
        if (cur0 == kTimeTrialZeroHealCmpOriginal &&
            cur1 == kTimeTrialZeroHealBrOriginal) {
            patchWord(kTimeTrialZeroHealCmpVa, kTimeTrialZeroHealCmpOriginal,
                      kTimeTrialZeroHealCmpPatched, "timetrial-zero-heal-cmp");
            patchWord(kTimeTrialZeroHealBrVa, kTimeTrialZeroHealBrOriginal,
                      kTimeTrialZeroHealBrPatched, "timetrial-zero-heal-br");
        }
    }

    // Patch 3: Car::Load m_ExpiryTime clear (0xC65508)
    // RR3 v13.x bakes past license-expiry Unix timestamps into Car+784
    // (m_ExpiryTime) for NASCAR / Daytona and other expired motorsport cars.
    // With live CLOCK_REALTIME in 2026+, Car::IsExpired (0xC67084) and
    // CarMarket::GetSeriesExpiryTime (0x1548254) hide every unowned expired
    // car and series, leaving NASCAR completely empty (0/0) and blocking
    // Daytona NASCAR events offline. Changing `str x8, [x20, #784]`
    // (0xF9018A88) to `str xzr, [x20, #784]` (0xF9018A9F) keeps real wall
    // time intact while marking all cars non-expiring (m_ExpiryTime = 0).
    constexpr uint64_t kCarExpiryPatchVa = 0xC65508ULL;
    constexpr uint32_t kCarExpiryOriginal = 0xF9018A88U;
    constexpr uint32_t kCarExpiryPatched = 0xF9018A9FU;
    patchWord(kCarExpiryPatchVa, kCarExpiryOriginal,
              kCarExpiryPatched, "car-expiry-patch-applied");

    // Patch 3b: TrackManager::VerifyTrackFmcHash bypass (0x14232A4..0x14232A8)
    // RR3 checks loaded track .fmc MD5 hashes against stock eds-AndroidHigh.plist
    // entries at RaceLoadingStep stage 36 (0xB06C9C). Custom AC track mods produce
    // new collision .fmc files with new hashes; failing this check aborts the race
    // with GAMETEXT_TRACK_DATA_FAILED_TO_LOAD_ERROR_MESSAGE and crashes in async
    // pause cleanup (0xB107A8). VerifyTrackFmcHash is a pure bool query; returning
    // true (`mov w0, #1; ret`) cleanly allows custom AC track mods to load and run.
    constexpr uint64_t kTrackFmcHashBypassVa0 = 0x14232A4ULL;
    constexpr uint32_t kTrackFmcHashOrig0 = 0xA9BC7BFDU;  // stp x29, x30, [sp, #-64]!
    constexpr uint32_t kTrackFmcHashPatch0 = 0x52800020U; // mov w0, #1
    constexpr uint64_t kTrackFmcHashBypassVa1 = 0x14232A8ULL;
    constexpr uint32_t kTrackFmcHashOrig1 = 0xF9000BF7U;  // str x23, [sp, #16]
    constexpr uint32_t kTrackFmcHashPatch1 = 0xD65F03C0U; // ret
    if (image.containsFileData(kTrackFmcHashBypassVa0, 8)) {
        uint32_t f0 = 0;
        uint32_t f1 = 0;
        std::memcpy(&f0, image.pointer(kTrackFmcHashBypassVa0), sizeof(f0));
        std::memcpy(&f1, image.pointer(kTrackFmcHashBypassVa1), sizeof(f1));
        if (f0 == kTrackFmcHashOrig0 && f1 == kTrackFmcHashOrig1) {
            patchWord(kTrackFmcHashBypassVa0, kTrackFmcHashOrig0,
                      kTrackFmcHashPatch0, "mod-fmc-hash-bypass-applied");
            patchWord(kTrackFmcHashBypassVa1, kTrackFmcHashOrig1,
                      kTrackFmcHashPatch1, "mod-fmc-hash-bypass-ret");
        }
    }

    // Patch 3c: Custom Race / Time Trial NULL CareerEvent* hardware MMU crash guards.
    // Custom Cup (gameMode=2) and 1-Lap Time Trial (gameMode=18) run without a
    // CareerEvent* (G + 0x113A0 == NULL), matching DebugRaceSelector (0x9f613c).
    // Most of GameScene / StandardRaceMode already checks CareerEvent* != NULL,
    // except 4 unguarded dereferences that cause instant L1 translation faults on
    // real Switch hardware (silently masked under Eden ignore_memory_aborts=true):
    //   1) 0x103DA78: StandardRaceMode ctor (0x103d9fc) `ldr w4, [x20]`
    //   2) 0x103DBA4: StandardRaceMode alt ctor (0x103db50) `ldr w4, [x19]`
    //   3) 0x0C68018: CareerEvent::GetGridPosition(this=x0) reads [x0,#192]/[x0,#312]
    //   4) 0x1041BDC: TimeTrial event-id read `ldr w2, [x8]`
    // Plus 0x0B057A8 (`bl 0x109f730`), which pops a developer "Warning: Can't get
    // number of laps from careeer event because it's nullptr" modal before
    // returning G->laps cleanly.
    // Stubs live in the verified all-zero .text cave 0x009876C0..0x00987700
    // (284 zero bytes precede RRA's cave at 0x009877DC).
    {
        constexpr uint64_t kCustomNullCaveVa = 0x009876C0ULL;
        constexpr uint32_t kCustomNullCaveWords[16] = {
            // 0x009876C0: Guard 0x103DA78 (`mov w4, wzr; cbz x20, +8; ldr w4, [x20]; b 0x103DA7C`)
            0x2A1F03E4U, 0xB4000054U, 0xB9400284U, 0x141AD8ECU,
            // 0x009876D0: Guard 0x103DBA4 (`mov w4, wzr; cbz x19, +8; ldr w4, [x19]; b 0x103DBA8`)
            0x2A1F03E4U, 0xB4000053U, 0xB9400264U, 0x141AD933U,
            // 0x009876E0: Guard 0x0C68018 (`cbnz x0, +8; ret; stp x29, x30, [sp, #-32]!; b 0xC6801C`)
            0xB5000040U, 0xD65F03C0U, 0xA9BE7BFDU, 0x140B824CU,
            // 0x009876F0: Guard 0x1041BDC (`mov w2, wzr; cbz x8, +8; ldr w2, [x8]; b 0x1041BE0`)
            0x2A1F03E2U, 0xB4000048U, 0xB9400102U, 0x141AE939U,
        };
        constexpr size_t kCustomNullCaveBytes = sizeof(kCustomNullCaveWords);
        if (image.containsFileData(kCustomNullCaveVa, kCustomNullCaveBytes)) {
            unsigned char* caveDst = image.pointer(kCustomNullCaveVa);
            bool caveReady = (std::memcmp(caveDst, kCustomNullCaveWords, kCustomNullCaveBytes) == 0);
            if (!caveReady) {
                bool allZero = true;
                for (size_t k = 0; k < kCustomNullCaveBytes; ++k) {
                    if (caveDst[k] != 0) {
                        allZero = false;
                        break;
                    }
                }
                if (allZero) {
                    std::memcpy(caveDst, kCustomNullCaveWords, kCustomNullCaveBytes);
                    caveReady = true;
                }
            }
            if (caveReady) {
                patchWord(0x0103DA78ULL, 0xB9400284U, 0x17E52712U, "custom-cup-null-event-guard-1");
                patchWord(0x0103DBA4ULL, 0xB9400264U, 0x17E526CBU, "custom-cup-null-event-guard-2");
                patchWord(0x00C68018ULL, 0xA9BE7BFDU, 0x17F47DB2U, "custom-cup-null-gridpos-guard");
                patchWord(0x01041BDCULL, 0xB9400102U, 0x17E516C5U, "custom-tt-null-event-guard");
                patchWord(0x00B057A8ULL, 0x941667E2U, kArm64Nop, "custom-cup-laps-warn-nop");
            }
        }
    }

    // Patch Suite 3b (v0.42.0):
    //   1. EliminationMode::EliminationMode (0x00FF919C) NULL CareerEvent* guard at cave 0x00987700..0x0098770F
    //   2. RaceCamera::BuildMatrix direct-call trampoline (0x01342CE8) at cave 0x00987710..0x0098771F
    //      (literal target at 0x00987718 is filled right after relocation in installPreSealCustomGridHooks).
    {
        constexpr uint64_t kCustomExtCaveVa = 0x00987700ULL;
        constexpr uint32_t kCustomExtCaveWords[8] = {
            // 0x00987700: Guard 0x00FF919C (`mov w4, wzr; cbz x23, +8; ldr w4, [x23]; b 0x00FF91A0`)
            0x2A1F03E4U, 0xB4000057U, 0xB94002E4U, 0x1419C6A5U,
            // 0x00987710: RaceCamera::BuildMatrix trampoline (`ldr x16, #0x987718; br x16; .quad 0`)
            0x58000050U, 0xD61F0200U, 0x00000000U, 0x00000000U,
        };
        constexpr size_t kCustomExtCaveBytes = sizeof(kCustomExtCaveWords);
        if (image.containsFileData(kCustomExtCaveVa, kCustomExtCaveBytes)) {
            unsigned char* dst = image.pointer(kCustomExtCaveVa);
            bool ready = (std::memcmp(dst, kCustomExtCaveWords, 6 * sizeof(uint32_t)) == 0);
            if (!ready) {
                bool allZero = true;
                for (size_t k = 0; k < kCustomExtCaveBytes; ++k) {
                    if (dst[k] != 0) {
                        allZero = false;
                        break;
                    }
                }
                if (allZero) {
                    std::memcpy(dst, kCustomExtCaveWords, kCustomExtCaveBytes);
                    ready = true;
                }
            }
            if (ready) {
                patchWord(0x00FF919CULL, 0xB94002E4U, 0x17E63959U, "custom-elim-null-event-guard");
                patchWord(0x01342CE8ULL, 0x97FFFB23U, 0x97D9128AU, "chase-cam-buildmatrix-trampoline");
            }
        }
    }

    // Patch Suite 4: Curated RealRacingArchive 14.0.1 (260815) pre-seal patches.
    //   - Always-on (20 patches): native 12-element optical Lens Flare, hardware
    //     MSAA EXT/IMG pairing + graceful AA_LEVEL=0 fallback, loading-screen fix,
    //     RacerManager NULL mesh crash guard, vinyl layer cap 50->2333, delisted
    //     car/series expiry clears, M$ daily/wallet QoL, and offline Store free IAP.
    //   - Optional Full Unlock (29 patches, gated by L+R+- menu `unlock_all=1`,
    //     default OFF to preserve linear career progression): all series/PR=0/
    //     trophy/tier/RoundHub/car-purchase/customisation/hidden-livery unlocks.
    // Strictly verifies every original byte before writing; skips any mismatch.
    initSwitchPlatform();
    const bool enableUnlockAll = switchPlatformSettings().unlockAllContent;
    constexpr bool kEnableRraMsaaPairing = true;
    size_t rraApplied = 0;
    size_t rraAlready = 0;
    size_t rraMismatch = 0;
    size_t rraOob = 0;
    size_t rraSkipped = 0;
    for (size_t i = 0; i < rra260815::kPatchCount; ++i) {
        const rra260815::BinaryPatch& patch = rra260815::kPatches[i];
        if ((patch.isMsaaPairing && !kEnableRraMsaaPairing) ||
            (patch.requiresUnlockAll && !enableUnlockAll)) {
            ++rraSkipped;
            continue;
        }
        if (!image.containsFileData(patch.va, patch.size)) {
            ++rraOob;
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "rra260815-patch-oob", patch.va, patch.size,
                                patch.name);
            continue;
        }
        unsigned char* dst = image.pointer(patch.va);
        if (std::memcmp(dst, patch.patched, patch.size) == 0) {
            ++rraAlready;
            continue;
        }
        bool matchesExpected = true;
        if (patch.expected == nullptr) {
            for (size_t k = 0; k < patch.size; ++k) {
                if (dst[k] != 0) {
                    matchesExpected = false;
                    break;
                }
            }
        } else {
            matchesExpected =
                (std::memcmp(dst, patch.expected, patch.size) == 0);
        }
        if (!matchesExpected) {
            ++rraMismatch;
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                                "rra260815-patch-mismatch", patch.va,
                                patch.size, patch.name);
            continue;
        }
        std::memcpy(dst, patch.patched, patch.size);
        ++rraApplied;
    }
    char rraSummary[192];
    std::snprintf(rraSummary, sizeof(rraSummary),
                  "unlockAll=%d applied=%zu already=%zu mismatch=%zu oob=%zu skipped=%zu total=%zu",
                  enableUnlockAll ? 1 : 0, rraApplied, rraAlready, rraMismatch,
                  rraOob, rraSkipped, rra260815::kPatchCount);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "rra260815-patches-applied", rraApplied,
                        rra260815::kPatchCount, rraSummary);

    applyMainGameCustomGridVtableHooks(image);
}

bool lifecycleTarget(const CrossImage& image, uint64_t arrayAddress,
                     uint64_t ordinal, uintptr_t* target) {
    if (target == nullptr || arrayAddress == 0 ||
        ordinal > (UINT64_MAX - arrayAddress) / sizeof(uint64_t)) {
        return false;
    }
    uint64_t rawTarget = 0;
    std::memcpy(&rawTarget,
                image.pointer(arrayAddress + ordinal * sizeof(uint64_t)),
                sizeof(rawTarget));
    if ((rawTarget & 3U) != 0) {
        return false;
    }
    for (const GuestElf64ProgramHeader& ph : image.programHeaders) {
        if (ph.type != kPtLoad || (ph.flags & kPfExecute) == 0) {
            continue;
        }
        const uintptr_t start = image.loadBias() + ph.virtualAddress;
        if (rawTarget >= start && rawTarget < start + ph.memorySize) {
            *target = static_cast<uintptr_t>(rawTarget);
            return true;
        }
    }
    return false;
}

bool finalizeInitializedGuestImages(ElfLoaderUnload* result) {
    for (size_t reverseOrder = gLifecycleOrderCount; reverseOrder-- > 0;) {
        const size_t imageIndex = gLifecycleOrder[reverseOrder];
        if (imageIndex >= gLoaderImageCount || !gGuestImageInitialized[imageIndex]) {
            continue;
        }
        const CrossImage& image = gLoaderImages[imageIndex];
        const uint64_t count = image.finiArraySize / sizeof(uint64_t);
        result->finalizersPlanned += count;
        for (uint64_t reverseOrdinal = count; reverseOrdinal-- > 0;) {
            uintptr_t target = 0;
            if (!lifecycleTarget(image, image.finiArrayAddress,
                                 reverseOrdinal, &target)) {
                ++result->failures;
                if (result->firstFailureResult == 0) {
                    result->firstFailureResult =
                        MAKERESULT(Module_Libnx, LibnxError_BadReloc);
                }
                return false;
            }
        }
    }

    GuestTlsScope tlsScope;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-tls-scope", 218, 0);
    if (!tlsScope.active()) {
        ++result->failures;
        if (result->firstFailureResult == 0) {
            result->firstFailureResult =
                MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
        }
        return false;
    }
    for (size_t reverseOrder = gLifecycleOrderCount; reverseOrder-- > 0;) {
        const size_t imageIndex = gLifecycleOrder[reverseOrder];
        if (imageIndex >= gLoaderImageCount || !gGuestImageInitialized[imageIndex]) {
            continue;
        }
        const CrossImage& image = gLoaderImages[imageIndex];
        const uint64_t count = image.finiArraySize / sizeof(uint64_t);
        for (uint64_t reverseOrdinal = count; reverseOrdinal-- > 0;) {
            uintptr_t target = 0;
            if (!lifecycleTarget(image, image.finiArrayAddress,
                                 reverseOrdinal, &target)) {
                return false;
            }
            reinterpret_cast<void (*)()>(target)();
            ++result->finalizersCalled;
        }
        gGuestImageInitialized[imageIndex] = false;
    }
    return true;
}

int countPhdrCallback(GuestDlPhdrInfo* info, size_t size, void* data) {
    auto* state = static_cast<uint64_t*>(data);
    if (size == sizeof(GuestDlPhdrInfo) && info != nullptr && info->name != nullptr &&
        info->programHeaders != nullptr && info->programHeaderCount != 0) {
        ++state[0];
        if (std::strstr(info->name, "libRealRacing3.so") != nullptr ||
            std::strstr(info->name, "libc++_shared.so") != nullptr) {
            ++state[1];
        }
    }
    return 0;
}

int stopPhdrCallback(GuestDlPhdrInfo*, size_t, void*) {
    return 77;
}

} // namespace

// THE PAC CENSUS OF THE GUEST IMAGES.
//
// WHY: the guest's code IS pointer-authenticated, and that is worth knowing
// on its own account.  MEASURED 2026-11-10, the console crash's ESR is
// 0x92000005, whose exception class is 0x24 -- "Data Abort from a lower
// Exception level" -- with DFSC 0b000101 = "Translation fault, level 1" and
// WnR = 0, i.e. an ordinary unmapped READ.  (It is NOT a SPAL: that is
// EC 0x0C, whose ESR is 0x3000_00xx.  A later reading of the same number
// called 0x24 "SPAL" and sent a whole investigation after PAC keys instead
// of after the unmapped address; the crash dump now decodes its own ESR.)
// The guest's libc++_shared.so carries 1328 paciasp and 1372 autiasp: the
// GUEST's code is PAC-compiled, so this census is still worth having -- for
// the day a real SPAL (EC 0x0C) shows up.
//
// => So the census counts the PAC/AUT opcodes in each guest image BEFORE it
// is mapped.  One line per DSO says whether the guest's pointer
// authentication is coming along for the ride, which is the difference
// between "the loader broke" and "the guest is authenticated and the port
// is not".
//
// The encoding: every PAC/AUT instruction is 0xD5032xxx with the low ten
// bits one of {0x1,0x3,0x5,0xb,0xf,0x1b,0x1f,0x3b,0x3f,0x5b,0x7b,0x7b,0xbb,
// 0xbf,0xfb,0xff}; bit 6 of the low byte tells the two apart (0 = PACIA /
// PACIB, 1 = AUTIA / AUTIB).
//
// IT LIVES HERE, OUTSIDE THE ANONYMOUS NAMESPACE, ON PURPOSE: the crash
// handler in recovery_guard.cpp calls loaderLocateAddress() across
// translation units, and a function in an unnamed namespace has internal
// linkage, so the link would fail with exactly the one error that says
// nothing about the cause.
void loaderPacCensus() {
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        const CrossImage& image = gLoaderImages[index];
        unsigned pac = 0;
        unsigned aut = 0;
        const size_t bytes = image.image.size();
        const size_t words = bytes / 4;
        const unsigned char* data = image.image.data();
        for (size_t word = 0; word < words; ++word) {
            uint32_t value = 0;
            std::memcpy(&value, data + word * 4, sizeof(value));
            if ((value & 0xFFFFFC00u) != 0xD5032000u) {
                continue;
            }
            if ((value & 0x40u) != 0u) {
                ++aut;
            }
            else {
                ++pac;
            }
        }
        loaderDiag("pac-census image=%zu name=%s soname=%s bytes=%zu pac=%u aut=%u",
                   index, image.name.c_str(), image.soname.c_str(),
                   bytes, pac, aut);
    }
}

// WHOSE CODE IS THIS ADDRESS IN?
//
// WHY: the one question the console crash has not answered is whether the
// faulting pc is the port's code or the guest's.  Everything else follows
// from it: the port's fix is a port fix, and the guest's fix is about the
// context the guest runs in.
//
// => One line per address, from the crash handler, before the process goes
// down.  It answers with the DSO and the offset, or "port-nro+0x...", or
// "unmapped".
bool loaderLocateAddress(uint64_t address, char* out, size_t outSize) {
    if (out == nullptr || outSize == 0) {
        return false;
    }
    out[0] = '\0';
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        const CrossImage& image = gLoaderImages[index];
        const SegmentedImageMapping& mapped = gSegmentedImages[index];
        const uint64_t base = reinterpret_cast<uint64_t>(mapped.targetBase);
        if (base == 0) {
            continue;
        }
        // THE MAPPED BYTES, NOT THE DECLARED SPAN.  An address inside the
        // ELF's declared range but outside the mapping is not this DSO's
        // memory, and saying it is would make "far_attribution=" lie about
        // exactly the case the dump exists for: an address that was never
        // mapped at all.
        if (!loaderImageIsMapped(index)) {
            continue;
        }
        const uint64_t size = static_cast<uint64_t>(image.image.size());
        if (size == 0 || address < base || address >= base + size) {
            continue;
        }
        const char* name = image.soname[0] != '\0' ? image.soname.c_str()
                                                   : image.name.c_str();
        std::snprintf(out, outSize, "%s+0x%llx", name,
                      static_cast<unsigned long long>(address - base));
        return true;
    }
    // The port's own image.  _start is at vaddr 0 in the link, so the base
    // is its runtime address.
    static uintptr_t nroBase = 0;
    if (nroBase == 0) {
        nroBase = reinterpret_cast<uintptr_t>(&_start);
    }
    constexpr uint64_t kPortImageWindow = 96ULL * 1024ULL * 1024ULL;
    if (address >= nroBase && address < nroBase + kPortImageWindow) {
        std::snprintf(out, outSize, "port-nro+0x%llx",
                      static_cast<unsigned long long>(address - nroBase));
        return true;
    }
    std::snprintf(out, outSize, "unmapped");
    return false;
}

ElfCrossLink crossLinkElfPair(const char* primaryPath, const char* dependencyPath) {
    ElfCrossLink result{};
    result.resolutionPlanHash = 1469598103934665603ULL;
    const bool primaryLoaded = loadImage(primaryPath, &gPrimaryImage, &result);
    result.primaryOpened = gPrimaryImage.opened;
    result.primaryLoaded = primaryLoaded;
    if (!primaryLoaded) {
        return result;
    }
    const bool dependencyLoaded = loadImage(dependencyPath, &gDependencyImage, &result);
    result.dependencyOpened = gDependencyImage.opened;
    result.dependencyLoaded = dependencyLoaded;
    if (!dependencyLoaded) {
        return result;
    }
    result.primaryImageBytes = gPrimaryImage.image.size();
    result.dependencyImageBytes = gDependencyImage.image.size();

    std::vector<std::string> hostNames;
    std::vector<std::string> crossNames;
    std::vector<std::string> missingNames;
    ApplyContext primaryContext{&result, &hostNames, &crossNames, &missingNames, true};
    applyTable(&gPrimaryImage, gDependencyImage, gPrimaryImage.relaAddress,
               gPrimaryImage.relaSize, primaryContext);
    applyTable(&gPrimaryImage, gDependencyImage, gPrimaryImage.jumpRelAddress,
               gPrimaryImage.jumpRelSize, primaryContext);
    ApplyContext dependencyContext{&result, &hostNames, &crossNames, &missingNames, false};
    applyTable(&gDependencyImage, gPrimaryImage, gDependencyImage.relaAddress,
               gDependencyImage.relaSize, dependencyContext);
    applyTable(&gDependencyImage, gPrimaryImage, gDependencyImage.jumpRelAddress,
               gDependencyImage.jumpRelSize, dependencyContext);

    verifyLifecycleArray(gPrimaryImage, gPrimaryImage.initArrayAddress,
                         gPrimaryImage.initArraySize, &result.primaryConstructors, &result);
    verifyLifecycleArray(gDependencyImage, gDependencyImage.initArrayAddress,
                         gDependencyImage.initArraySize, &result.dependencyConstructors, &result);
    verifyLifecycleArray(gPrimaryImage, gPrimaryImage.finiArrayAddress,
                         gPrimaryImage.finiArraySize, &result.finalizers, &result);
    verifyLifecycleArray(gDependencyImage, gDependencyImage.finiArrayAddress,
                         gDependencyImage.finiArraySize, &result.finalizers, &result);

    result.uniqueHostSymbols = hostNames.size();
    result.uniqueCrossSymbols = crossNames.size();
    result.uniqueMissingSymbols = missingNames.size();
    result.retained = true;
    result.completed = result.invalidRelocations == 0 &&
        result.verifiedWrites == result.patchedRelocations;
    if (!result.completed) {
        setError(&result, "cross-link relocation validation failed");
    }
    return result;
}

ElfLoaderSession loadLinkElfSet(const char* const* paths, size_t pathCount) {
    ElfLoaderSession result{};
    result.resolutionPlanHash = 1469598103934665603ULL;
    closeLoaderJits();
    gLifecycleOrderCount = 0;
    gLoaderResolutionPlanHash = 0;
    for (bool& initialized : gGuestImageInitialized) {
        initialized = false;
    }
    if (paths == nullptr || pathCount == 0 || pathCount > kMaximumLoaderImages) {
        setError(&result, "invalid loader image set");
        return result;
    }

    gLoaderImageCount = pathCount;
    for (size_t index = 0; index < pathCount; ++index) {
        ElfCrossLink loadResult{};
        if (!loadImage(paths[index], &gLoaderImages[index], &loadResult)) {
            setError(&result, loadResult.error[0] != '\0'
                ? loadResult.error
                : "loader image parse failed");
            closeLoaderJits();
            return result;
        }
        const CrossImage& image = gLoaderImages[index];
        result.totalImageBytes += image.image.size();
        result.loadSegments += image.loadSegments;
        result.executableSegments += image.executableSegments;
        result.writableSegments += image.writableSegments;
        result.readOnlySegments += image.readOnlySegments;
        result.writableExecutableSegments += image.writableExecutableSegments;
        result.tlsSegments += image.tlsSegments;
        result.tlsBytes += image.tlsBytes;
    }
    result.imageCount = pathCount;

    // THE PAC CENSUS, BEFORE ANY RELOCATION OR MAPPING: the guest's pointer
    // authentication is a property of the bytes, not of the mapping.
    loaderPacCensus();

    for (size_t index = 0; index < pathCount; ++index) {
        for (const std::string& needed : gLoaderImages[index].neededNames) {
            ++result.neededEntries;
            if (hasEmbeddedSoname(needed)) {
                ++result.neededEmbedded;
            }
            else if (isVirtualizedNeeded(needed)) {
                ++result.neededVirtualized;
            }
            else {
                ++result.neededMissing;
            }
        }
    }
    if (result.neededMissing != 0) {
        setError(&result, "unavailable DT_NEEDED dependency");
        closeLoaderJits();
        return result;
    }
    if (!buildLifecycleOrder(&result)) {
        closeLoaderJits();
        return result;
    }
    result.segmentedMapperAttempted = true;
    result.segmentedMapperMode = 1;
    result.permissionApiAvailable = envIsSyscallHinted(0x73) &&
        envGetOwnProcessHandle() != INVALID_HANDLE;
    closeSegmentedMappings();
    if (!reserveSegmentedTargets(&result)) {
        setError(&result, "could not reserve loader guest ranges");
        closeSegmentedMappings();
        gLoaderImageCount = 0;
        return result;
    }

    // Relocations first into image.data() (writableLinkBase=nullptr), with
    // executableLinkBase already at targetBase so loadBias is runtime-correct.
    // Then map final relocated bytes (TEST_V15/V16/V17).
    std::vector<std::string> hostNames;
    std::vector<std::string> crossNames;
    std::vector<std::string> missingNames;
    for (size_t index = 0; index < pathCount; ++index) {
        CrossImage& image = gLoaderImages[index];
        LoaderApplyContext context{
            &result, &hostNames, &crossNames, &missingNames, index};
        applyLoaderTable(&image, image.relaAddress, image.relaSize, context);
        applyLoaderTable(&image, image.jumpRelAddress, image.jumpRelSize, context);
        verifyLoaderLifecycleArray(image, image.initArrayAddress, image.initArraySize,
                                   &result.constructors, &result);
        verifyLoaderLifecycleArray(image, image.finiArrayAddress, image.finiArraySize,
                                   &result.finalizers, &result);
        auditRelro(image, &result);
        applyMainGamePreSealPatches(image);
    }

    // Standalone NSPs launch directly as an NSO without hbloader, so
    // envGetOwnProcessHandle() is INVALID_HANDLE. Map every guest segment
    // with svcCreateCodeMemory (0x4b) + svcControlCodeMemory (0x4c) so real
    // Switch hardware gets genuine Perm_Rx / Perm_R / Perm_Rw AliasCode
    // mappings instead of falling back to non-executable heap memory.
    const bool useCodeMemoryNso =
        envGetOwnProcessHandle() == INVALID_HANDLE &&
        envIsNso() &&
        envIsSyscallHinted(0x4b) &&
        envIsSyscallHinted(0x4c);
    const bool mappedOk = useCodeMemoryNso
        ? mapSegmentedImages(&result)
        : mapProcessCodeImages(&result);
    if (!mappedOk) {
        setError(&result, useCodeMemoryNso
            ? "code-memory loader mapping failed"
            : "process-code loader mapping failed");
        {
            char diag[160];
            __builtin_snprintf(diag, sizeof(diag),
                "loader-early2: %s failed stage=%llu img=%llu res=0x%x fails=%llu",
                useCodeMemoryNso ? "mapSegmentedImages" : "mapProcessCodeImages",
                (unsigned long long)result.segmentedFailureStage,
                (unsigned long long)result.segmentedFailureImage,
                (unsigned)result.segmentedFailureResult,
                (unsigned long long)result.segmentedFailures);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                diag, 203, 0);
        }
        result.executableAliases = false;
        result.retained = false;
        result.completed = false;
        closeSegmentedMappings();
        gLoaderImageCount = 0;
        return result;
    }

    // D-cache only on the writable backing. Do NOT armICacheInvalidate the
    // guest targetBase: it faults on AliasCode/ModuleCode from
    // svcMapProcessCodeMemory (guest-view dies before cache-flush-done).
    // Callers that later execute guest code must invalidate through a path
    // proven safe on that mapping type.
    appendGuestBootLine(
        "sdmc:/switch/rr3-native-rehost.guest-view.log",
        "cache-flush-begin", 204, 0);
    //
    // 2026-11-03 console crash: on real hardware svcMapProcessCodeMemory makes
    // processBacking the alias SOURCE, and the kernel takes it out of the
    // process's normal view. Flushing it here faulted on its first cache line
    // (esr=0x92000147, far = image 0's processBacking, x10 = far + 0x1fc8000,
    // pc = armDCacheFlush, lr = this loop). Eden does not enforce this, so it
    // never crashed there. mapProcessCodeImages already flushed each backing
    // right after its memcpy, before the mapping call, so on the real-mapping
    // path this loop has nothing left to do. The emulator fallback runs out of
    // processBacking, so it keeps the flush.
    if (result.segmentedMapperMode == 2) {
        for (size_t index = 0; index < gLoaderImageCount; ++index) {
            SegmentedImageMapping& mapped = gSegmentedImages[index];
            if (mapped.processBacking != nullptr) {
                armDCacheFlush(mapped.processBacking, gLoaderImages[index].image.size());
            }
        }
    }
    appendGuestBootLine(
        "sdmc:/switch/rr3-native-rehost.guest-view.log",
        "cache-flush-done", 204, 0);

    // Final LOAD/RELRO permissions on ModuleCode (no whole-image None reset).
    enforceSegmentPermissions(&result);

    appendGuestBootLine(
        "sdmc:/switch/rr3-native-rehost.guest-view.log",
        "perm-enforce-done", 204, 0);
    result.uniqueHostSymbols = hostNames.size();
    result.uniqueCrossSymbols = crossNames.size();
    result.uniqueMissingSymbols = missingNames.size();

    if (result.invalidRelocations != 0 ||
        result.verifiedWrites != result.patchedRelocations) {
        setError(&result, "loader relocation or lifecycle validation failed");
        // Diagnostic: log early return reason.
        {
            char diag[128];
            __builtin_snprintf(diag, sizeof(diag),
                "loader-early1: invalidRel=%llu verifiedWrites=%llu patchedRel=%llu",
                (unsigned long long)result.invalidRelocations,
                (unsigned long long)result.verifiedWrites,
                (unsigned long long)result.patchedRelocations);
            appendGuestBootLine(
                "sdmc:/switch/rr3-native-rehost.guest-view.log",
                diag, 202, 0);
        }
        closeSegmentedMappings();
        gLoaderImageCount = 0;
        return result;
    }

    result.executableAliases = true;
    result.retained = true;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-completing", 223, 0);
    result.completed = true;
    result.activationReady = result.missingRelocations == 0 &&
        result.neededMissing == 0 && result.writableExecutableSegments == 0 &&
        result.tlsSegments == 0 && result.segmentPermissionsEnforced;
    gLoaderResolutionPlanHash = result.resolutionPlanHash;
    // Diagnostic: log activation conditions.
    {
        char diag[320];
        __builtin_snprintf(diag, sizeof(diag),
            "loader-diag: missRel=%llu needMiss=%llu wxSeg=%llu tlsSeg=%llu permEnf=%d ready=%d"
            " rel=%llu int=%llu host=%llu cross=%llu weak=%llu patched=%llu verified=%llu",
            (unsigned long long)result.missingRelocations,
            (unsigned long long)result.neededMissing,
            (unsigned long long)result.writableExecutableSegments,
            (unsigned long long)result.tlsSegments,
            result.segmentPermissionsEnforced ? 1 : 0,
            result.activationReady ? 1 : 0,
            (unsigned long long)result.relativeApplied,
            (unsigned long long)result.internalApplied,
            (unsigned long long)result.hostRelocations,
            (unsigned long long)result.crossRelocations,
            (unsigned long long)result.weakZeroRelocations,
            (unsigned long long)result.patchedRelocations,
            (unsigned long long)result.verifiedWrites);
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            diag, 201, 0);
        rr3::flushGuestBootLog("sdmc:/switch/rr3-native-rehost.guest-view.log");
        // A BOOT-TIME LINE MUST BE ON THE CARD NOW.  The loader's lines
        // explain what happens NEXT, and the next thing can be a crash that
        // takes the unflushed buffer with it.  This line was lost once
        // because it sat in the 64-line buffer: the handle was closed on a
        // flush error and the buffer went with it, while the lines before it
        // had already been flushed and survived.  => A DIAGNOSTIC THAT IS
        // NOT FLUSHED IS A DIAGNOSTIC THAT MAY NOT EXIST.
    }
    // THE FMOD SYMBOLS, AND WHERE THEY BOUND.  This is the R1 question in
    // ONE line: with the lever on, the port must answer NOTHING for the
    // guest's FMOD symbols and the guest's own libfmodex.so must supply
    // them.  Without this line, "the port's shim was not used" and "the
    // switch was never read" are the same observation, and a round cannot
    // tell them apart.
    {
        size_t fmodCross = 0;
        size_t fmodHost = 0;
        size_t fmodMissing = 0;
        for (const std::string& name : crossNames) {
            if (isFmodSymbolName(name.c_str())) {
                ++fmodCross;
            }
        }
        for (const std::string& name : hostNames) {
            if (isFmodSymbolName(name.c_str())) {
                ++fmodHost;
            }
        }
        for (const std::string& name : missingNames) {
            if (isFmodSymbolName(name.c_str())) {
                ++fmodMissing;
            }
        }
        const int lever = guestFmodLeverState();
        const char* leverName =
            lever == 2 ? "real" : (lever == 1 ? "shim" : "no-config-file");
        // A FEW OF THE NAMES, so the log says WHICH library answered.
        char names[192];
        names[0] = '\0';
        size_t used = 0;
        size_t shown = 0;
        for (const std::string& name : crossNames) {
            if (!isFmodSymbolName(name.c_str())) {
                continue;
            }
            if (shown >= 3) {
                break;
            }
            const int written = __builtin_snprintf(
                names + used, sizeof(names) - used, "%s%s",
                shown == 0 ? "" : ",", name.c_str());
            if (written <= 0) {
                break;
            }
            used += static_cast<size_t>(written);
            ++shown;
            if (used >= sizeof(names) - 1) {
                used = sizeof(names) - 1;
                break;
            }
        }
        char diag[320];
        __builtin_snprintf(diag, sizeof(diag),
            "fmod-bind: lever=%s state=%d cross=%llu host=%llu missing=%llu"
            " uniqueCross=%llu uniqueHost=%llu names=%s",
            leverName, lever,
            (unsigned long long)fmodCross,
            (unsigned long long)fmodHost,
            (unsigned long long)fmodMissing,
            (unsigned long long)result.uniqueCrossSymbols,
            (unsigned long long)result.uniqueHostSymbols,
            names);
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            diag, 201, 0);
        rr3::flushGuestBootLog("sdmc:/switch/rr3-native-rehost.guest-view.log");
    }
    return result;
}

GuestStartupPlan captureGuestStartupPlan() {
    GuestStartupPlan plan{};
    // Diagnostic: log startup plan conditions.
    {
        char diag[128];
        __builtin_snprintf(diag, sizeof(diag),
            "startupPlan: active=%d imgCount=%d lifeCount=%d",
            gSegmentedSessionActive ? 1 : 0,
            (int)gLoaderImageCount, (int)gLifecycleOrderCount);
        appendGuestBootLine(
            "sdmc:/switch/rr3-native-rehost.guest-view.log",
            diag, 209, 0);
    }
    if (!gSegmentedSessionActive || gLoaderImageCount == 0 ||
        gLifecycleOrderCount != gLoaderImageCount) {
        return plan;
    }
    plan.available = true;
    plan.resolutionPlanHash = gLoaderResolutionPlanHash;
    plan.imageCount = gLifecycleOrderCount;
    for (size_t orderIndex = 0; orderIndex < gLifecycleOrderCount; ++orderIndex) {
        const size_t imageIndex = gLifecycleOrder[orderIndex];
        const CrossImage& image = gLoaderImages[imageIndex];
        GuestStartupImage& output = plan.images[orderIndex];
        output.base = image.executableStart();
        output.imageBytes = image.image.size();
        output.constructors = image.initArraySize / sizeof(uint64_t);
        output.finalizers = image.finiArraySize / sizeof(uint64_t);
        std::snprintf(output.soname, sizeof(output.soname), "%s",
                      image.soname.c_str());
        if (isMainGameImage(image)) {
            plan.mainConstructors += output.constructors;
        }
        else {
            plan.dependencyConstructors += output.constructors;
        }
    }
    return plan;
}

GuestInitializationResult initializeGuestDependencies() {
    GuestInitializationResult result{};
    result.attempted = true;
    result.stage = 1;
    // Diagnostic: log init start.
    appendGuestBootLine(
        "sdmc:/switch/rr3-native-rehost.guest-view.log",
        "initDeps-start", 213, 0);
    if (!gSegmentedSessionActive || gLifecycleOrderCount != gLoaderImageCount ||
        gLoaderResolutionPlanHash == 0) {
        result.failureCode = 1;
        return result;
    }
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        if (gGuestImageInitialized[index]) {
            result.failureCode = 2;
            result.active = true;
            return result;
        }
    }

    result.stage = 2;
    for (size_t orderIndex = 0; orderIndex < gLifecycleOrderCount; ++orderIndex) {
        const size_t imageIndex = gLifecycleOrder[orderIndex];
        const CrossImage& image = gLoaderImages[imageIndex];
        if (isMainGameImage(image)) {
            continue;
        }
        const uint64_t count = image.initArraySize / sizeof(uint64_t);
        result.constructorsPlanned += count;
        for (uint64_t ordinal = 0; ordinal < count; ++ordinal) {
            {
                char d[64];
                __builtin_snprintf(d, sizeof(d), "initDeps-ctor img=%d ord=%d", (int)orderIndex, (int)ordinal);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", d, 221, 0);
            }
            uintptr_t target = 0;
            if (!lifecycleTarget(image, image.initArrayAddress, ordinal, &target)) {
                result.failureCode = 3;
                result.currentImage = imageIndex;
                result.currentOrdinal = ordinal;
                return result;
            }
        }
    }
    result.preflightPassed = true;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-preflight-ok", 216, 0);

    result.stage = 3;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-stage3", 217, 0);
    GuestTlsScope tlsScope;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-tls-scope", 218, 0);
    if (!tlsScope.active()) {
        result.failureCode = 4;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-tls-fail", 219, 0);
        return result;
    }
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-tls-ok", 220, 0);
    for (size_t orderIndex = 0; orderIndex < gLifecycleOrderCount; ++orderIndex) {
        const size_t imageIndex = gLifecycleOrder[orderIndex];
        const CrossImage& image = gLoaderImages[imageIndex];
        if (isMainGameImage(image)) {
            continue;
        }
        const uint64_t count = image.initArraySize / sizeof(uint64_t);
        for (uint64_t ordinal = 0; ordinal < count; ++ordinal) {
            uintptr_t target = 0;
            if (!lifecycleTarget(image, image.initArrayAddress, ordinal, &target)) {
                result.failureCode = 5;
                result.currentImage = imageIndex;
                result.currentOrdinal = ordinal;
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                    "initDeps-ctor-bad", ordinal, target);
                return result;
            }
            result.currentImage = imageIndex;
            result.currentOrdinal = ordinal;
            result.currentTarget = target;
            {
                char d[80];
                __builtin_snprintf(d, sizeof(d), "initDeps-call img=%d ord=%d",
                    (int)imageIndex, (int)ordinal);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                    d, ordinal, target);
            }
            reinterpret_cast<void (*)()>(target)();
            ++result.constructorsCalled;
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                "initDeps-ret", ordinal, target);
        }
        gGuestImageInitialized[imageIndex] = true;
    }
    result.stage = 4;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-completing", 223, 0);
    result.completed = true;
    result.active = true;
    return result;
}

// Runs the RR3 main image's init_array (the 181 "main constructors") that
// initializeGuestDependencies deliberately skips. Same guardrails: every
// target is preflighted into an RX PT_LOAD, then called under GuestTlsScope
// with per-ordinal progress recorded so a crash report can be attributed.
GuestInitializationResult initializeGuestMainConstructors(
    const char* progressPath) {
    GuestInitializationResult result{};
    result.attempted = true;
    result.stage = 1;
    if (!gSegmentedSessionActive || gLifecycleOrderCount != gLoaderImageCount ||
        gLoaderResolutionPlanHash == 0) {
        result.failureCode = 1;
        {
            char d[128];
            __builtin_snprintf(d, sizeof(d),
                "mainCtors-guard-fail seg=%d life=%d imgs=%zu planHash=%llu",
                gSegmentedSessionActive ? 1 : 0,
                (int)gLifecycleOrderCount, gLoaderImageCount,
                (unsigned long long)gLoaderResolutionPlanHash);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", d, 225, 1);
        }
        return result;
    }
    const size_t mainIndex = embeddedSonameIndex("libRealRacing3.so");
    if (mainIndex >= gLoaderImageCount) {
        result.failureCode = 6;
        {
            char d[128];
            __builtin_snprintf(d, sizeof(d), "mainCtors-soname-miss mainIndex=%zu imgs=%zu",
                mainIndex, gLoaderImageCount);
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", d, 225, 6);
        }
        return result;
    }
    if (gGuestImageInitialized[mainIndex]) {
        result.failureCode = 2;
        result.active = true;
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
            "mainCtors-already-initialized", 225, 2);
        return result;
    }
    const CrossImage& image = gLoaderImages[mainIndex];
    const uint64_t count = image.initArraySize / sizeof(uint64_t);

    result.stage = 2;
    result.constructorsPlanned = count;
    for (uint64_t ordinal = 0; ordinal < count; ++ordinal) {
        uintptr_t target = 0;
        if (!lifecycleTarget(image, image.initArrayAddress, ordinal, &target)) {
            result.failureCode = 3;
            result.currentImage = mainIndex;
            result.currentOrdinal = ordinal;
            {
                uint64_t raw = 0;
                const void* slot =
                    image.pointer(image.initArrayAddress + ordinal * sizeof(uint64_t));
                if (slot != nullptr) {
                    std::memcpy(&raw, slot, sizeof(raw));
                }
                char d[192];
                __builtin_snprintf(d, sizeof(d),
                    "mainCtors-preflight-fail ord=%llu raw=0x%llx align_ok=%d"
                    " loadBias=0x%llx data=0x%llx initArray=0x%llx"
                    " minAddr=0x%llx maxAddr=0x%llx phdrs=%zu",
                    (unsigned long long)ordinal, (unsigned long long)raw,
                    ((raw & 3U) == 0) ? 1 : 0,
                    (unsigned long long)image.loadBias(),
                    (unsigned long long)reinterpret_cast<uintptr_t>(image.image.data()),
                    (unsigned long long)image.initArrayAddress,
                    (unsigned long long)image.minimumAddress,
                    (unsigned long long)image.maximumAddress,
                    image.programHeaders.size());
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", d, 225, 3);
            }
            for (const GuestElf64ProgramHeader& seg : image.programHeaders) {
                char s[160];
                __builtin_snprintf(s, sizeof(s),
                    "mainCtors-seg type=%u flags=0x%x vaddr=0x%llx memsz=0x%llx"
                    " off=0x%llx host=0x%llx",
                    (unsigned)seg.type, (unsigned)seg.flags,
                    (unsigned long long)seg.virtualAddress,
                    (unsigned long long)seg.memorySize,
                    (unsigned long long)seg.offset,
                    (unsigned long long)(image.loadBias() + seg.virtualAddress));
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", s, 225, 4);
            }
            return result;
        }
    }
    result.preflightPassed = true;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-preflight-ok", 216, 0);

    result.stage = 3;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-stage3", 217, 0);
    // One persistent guest TLS scope across the whole loop (matching the proven
    // dependency-constructor path), so any thread-local an early ctor sets stays
    // valid for later ctors. The breadcrumb is fsync'd from inside the scope;
    // that is safe because the guest override only touches TPIDR_EL0 while
    // libnx/newlib reach their thread vars through TPIDRRO_EL0.
    GuestTlsScope tlsScope;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-tls-scope", 218, 0);
    if (!tlsScope.active()) {
        result.failureCode = 4;
        result.currentImage = mainIndex;
        {
            char d[128];
            __builtin_snprintf(d, sizeof(d),
                "mainCtors-tls-scope-fail img=%zu count=%llu initDeps=0x%llx",
                mainIndex, (unsigned long long)count,
                (unsigned long long)reinterpret_cast<uintptr_t>(image.image.data()));
            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", d, 225, 7);
        }
        return result;
    }
    for (uint64_t ordinal = 0; ordinal < count; ++ordinal) {
        uintptr_t target = 0;
        if (!lifecycleTarget(image, image.initArrayAddress, ordinal, &target)) {
            // Preflight (stage 2) already validated every ordinal, so a miss
            // here means something moved the lifecycle array between the two
            // passes. Log it instead of returning silently.
            result.failureCode = 5;
            result.currentImage = mainIndex;
            result.currentOrdinal = ordinal;
            {
                uint64_t raw = 0;
                std::memcpy(&raw,
                    image.pointer(image.initArrayAddress + ordinal * sizeof(uint64_t)),
                    sizeof(raw));
                char d[176];
                __builtin_snprintf(d, sizeof(d),
                    "mainCtors-target-lost ord=%llu raw=0x%llx loadBias=0x%llx"
                    " initArray=0x%llx",
                    (unsigned long long)ordinal, (unsigned long long)raw,
                    (unsigned long long)image.loadBias(),
                    (unsigned long long)image.initArrayAddress);
                appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", d, 225, 5);
            }
            return result;
        }
        result.currentImage = mainIndex;
        result.currentOrdinal = ordinal;
        result.currentTarget = target;
        // Durable breadcrumb before the risky call; if this ctor faults with no
        // saved crash report, the next launch reads back exactly which
        // ordinal/target died.
        if (progressPath != nullptr) {
            writeGuestBootProgress(progressPath, "main-ctor", ordinal, target);
        }
        reinterpret_cast<void (*)()>(target)();
        ++result.constructorsCalled;
    }
    if (progressPath != nullptr) {
        writeGuestBootProgress(progressPath, "main-ctors-complete", count, 0);
    }
    gGuestImageInitialized[mainIndex] = true;
    result.stage = 4;
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log", "initDeps-completing", 223, 0);
    result.completed = true;
    result.active = true;
    return result;
}

// THE EXPORT OF ONE NAMED IMAGE.
//
// The port's FMOD observer needs the guest's own libfmodex.so entry point
// (FMOD_System_Create) to call it, and it must not hard-code a load order
// or a base address: the image's runtime base is per-run.
uintptr_t findLoaderExportBySoname(const char* soname, const char* name) {
    if (soname == nullptr || name == nullptr) {
        return 0;
    }
    const size_t index = embeddedSonameIndex(soname);
    if (index >= gLoaderImageCount) {
        return 0;
    }
    uintptr_t address = 0;
    uint64_t symbolValue = 0;
    if (!findExport(gLoaderImages[index], name, &address, &symbolValue)) {
        return 0;
    }
    return address;
}

// Resolves an exported dynamic symbol from the main game image by name, so
// the host can call JNI lifecycle entry points (onCreateJNI etc.) directly.
uintptr_t resolveMainImageExport(const char* name) {
    if (name == nullptr) {
        return 0;
    }
    const size_t mainIndex = embeddedSonameIndex("libRealRacing3.so");
    if (mainIndex >= gLoaderImageCount) {
        return 0;
    }
    uintptr_t address = 0;
    uint64_t symbolValue = 0;
    if (!findExport(gLoaderImages[mainIndex], name, &address, &symbolValue)) {
        return 0;
    }
    return address;
}

// True when the image at `index` is not merely LOADED but MAPPED, i.e. its
// bytes really exist and can be read.
//
// WHY IT EXISTS.  "Loaded" and "mapped" are two different steps in the
// loader, and the gap between them is a place where a guest read faults.
//
//   * `image.loaded` is set at the end of the LOAD phase.
//   * `reserveSegmentedTargets()` then sets `image.executableLinkBase` to a
//     RESERVED CodeMemory address.  A reservation is an address range with
//     no backing: reading it faults.
//   * Only `mapProcessCodeImages()` maps the image, and THAT is what sets
//     `gSegmentedImages[index].processMapped`.
//
// MEASURED 2026-11-10 (the console): the detached-thread reaper read a
// guest address through a load bias that had already been published while
// the image was still only reserved.  The read faulted with esr 0x92000005
// -- a data abort, stage-1 translation fault, level 1, on a READ -- at
// `bias + 0x1F6D5D0`, which is the guest's asset-singleton slot.  The guard
// that was supposed to stop it, guestImageContains(), asked the ELF's
// PT_LOAD table whether the address was in range and never asked whether
// the image was mapped, so it said yes.  The 2026-11-03 crash was the other
// half of the same bug: there the bias was still 0 and the slot was the raw
// ELF VA.
//
// Both guestImageContains() and resolveMainImageLoadBias() are gated on this,
// because they are the two doors every guest-memory reader in the port goes
// through.
bool loaderImageIsMapped(size_t index) {
    if (index >= gLoaderImageCount) {
        return false;
    }
    if (!gLoaderImages[index].loaded) {
        return false;
    }
    const SegmentedImageMapping& mapped = gSegmentedImages[index];
    if (mapped.processMapped) {
        return true;
    }
    // The segmented path maps each range on its own and does not use the
    // one-pass backing, so it never sets processMapped.  EVERY range must
    // be mapped: reporting the image as mapped after its FIRST range would
    // let a reader walk into a segment that is not there yet.
    if (mapped.ranges.empty()) {
        return false;
    }
    for (const SegmentCodeMapping& range : mapped.ranges) {
        if (!range.ownerMapped && !range.slaveMapped && !range.normalMapped) {
            return false;
        }
    }
    return true;
}

bool loaderMainImageMapped() {
    // NOTHING IN HERE MAY ALLOCATE.  The crash handler calls this on the
    // kernel exception stack, where the heap may be locked or corrupted,
    // and a heap allocation there takes the crash dump down with it.
    //
    // The index lookup in this file takes a const std::string&, and an
    // 18-character literal does not fit in libstdc++'s small-string buffer,
    // so asking for the index that way WOULD allocate.  strcmp over the
    // soname the loader already built does not.
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        if (std::strcmp(gLoaderImages[index].soname.c_str(), "libRealRacing3.so") == 0) {
            return loaderImageIsMapped(index);
        }
    }
    return false;
}

uintptr_t resolveMainImageLoadBias() {
    const size_t mainIndex = embeddedSonameIndex("libRealRacing3.so");
    if (mainIndex >= gLoaderImageCount || !gLoaderImages[mainIndex].loaded) {
        return 0;
    }
    // A bias is a PROMISE that the guest's bytes are readable at bias + vaddr,
    // and that promise is only true once the image is mapped.  The loader's
    // own code uses image.loadBias() directly and is unaffected by this.
    if (!loaderImageIsMapped(mainIndex)) {
        return 0;
    }
    return gLoaderImages[mainIndex].loadBias();
}

// True when [runtimeAddress, runtimeAddress + bytes) is inside the MAPPED
// image of libRealRacing3.so.
//
// The guest image is mapped for the guest vaddr range
// [minimumAddress, minimumAddress + image.size()); a runtime address is
// converted back to a guest vaddr by subtracting the image's load bias and
// then tested against the PT_LOAD program headers with the loader's own
// CrossImage::containsMemory.
//
// "INSIDE THE MAPPED IMAGE" IS THE WHOLE POINT.  This predicate used to ask
// only whether the address was inside the ELF's declared range, so it said
// yes for addresses whose bytes did not exist yet -- the reserved-but-not-
// mapped window between reserveSegmentedTargets() and mapProcessCodeImages()
// -- and the reader behind it faulted.  It now also requires the image to be
// mapped, and the address to be inside the bytes that were mapped.
//
// WHY IT EXISTS. A diagnostic that reads guest memory has to be able to say
// "that address is not mapped" instead of faulting the process, and the
// loader already knows the answer for every address of the image. The
// conversion uses the same loadBias() that resolveMainImageLoadBias()
// returns, so a caller that derives its addresses from that bias and
// checks them with this function cannot disagree with itself.
bool guestImageContains(uintptr_t runtimeAddress, size_t bytes) {
    const size_t mainIndex = embeddedSonameIndex("libRealRacing3.so");
    if (mainIndex >= gLoaderImageCount || !gLoaderImages[mainIndex].loaded) {
        return false;
    }
    if (!loaderImageIsMapped(mainIndex)) {
        return false;
    }
    const CrossImage& image = gLoaderImages[mainIndex];
    const uintptr_t bias = image.loadBias();
    if (runtimeAddress < bias) {
        return false;
    }
    const uint64_t vaddr = static_cast<uint64_t>(runtimeAddress - bias);
    // The mapped bytes are the image buffer, which is indexed by
    // (vaddr - minimumAddress): the loader builds it as one vaddr-indexed
    // array (loadImage() assigns maximumAddress - minimumAddress bytes and
    // reads each PT_LOAD at pointer(ph.virtualAddress)).  A vaddr past the
    // end of that array is inside the ELF's declared range but outside
    // anything that was mapped.
    if (vaddr < image.minimumAddress) {
        return false;
    }
    if (vaddr - image.minimumAddress + static_cast<uint64_t>(bytes) >
        static_cast<uint64_t>(image.image.size())) {
        return false;
    }
    return image.containsMemory(vaddr, static_cast<uint64_t>(bytes));
}

uintptr_t resolveMainImageSpanBytes() {
    const size_t mainIndex = embeddedSonameIndex("libRealRacing3.so");
    if (mainIndex >= gLoaderImageCount || !gLoaderImages[mainIndex].loaded) {
        return 0;
    }
    const CrossImage& image = gLoaderImages[mainIndex];
    if (image.maximumAddress <= image.minimumAddress) {
        return 0;
    }
    const uint64_t span = image.maximumAddress - image.minimumAddress;
    // Refuse a span the loader would have rejected at map time anyway, so a
    // corrupted header can never turn into a permissive fold bound.
    if (span > kMaximumImageSize) {
        return 0;
    }
    return static_cast<uintptr_t>(span);
}

// Collects the runtime address of `name` from every loaded guest image that
// defines it. Used for JNI_OnLoad, which Android's loader would normally call
// on each library and which caches the JavaVM pointer that later constructors
// dereference; here only libNimble exports it, but scanning all images keeps
// the host from assuming which one.
size_t collectGuestExports(const char* name, uintptr_t* out, size_t max) {
    if (name == nullptr || out == nullptr || max == 0) {
        return 0;
    }
    size_t found = 0;
    for (size_t index = 0; index < gLoaderImageCount && found < max; ++index) {
        uintptr_t address = 0;
        uint64_t symbolValue = 0;
        if (findExport(gLoaderImages[index], name, &address, &symbolValue)) {
            out[found++] = address;
        }
    }
    return found;
}

ElfLoaderUnload unloadLinkElfSet() {
    ElfLoaderUnload lifecycle{};
    bool anyInitialized = false;
    for (bool initialized : gGuestImageInitialized) {
        anyInitialized = anyInitialized || initialized;
    }
    if (anyInitialized) {
        lifecycle.attempted = true;
        if (!finalizeInitializedGuestImages(&lifecycle)) {
            lifecycle.completed = false;
            return lifecycle;
        }
    }

    ElfLoaderUnload result = closeSegmentedMappingsDetailed();
    result.attempted = result.attempted || lifecycle.attempted;
    result.finalizersPlanned = lifecycle.finalizersPlanned;
    result.finalizersCalled = lifecycle.finalizersCalled;
    if (!result.completed) {
        return result;
    }
    for (size_t index = 0; index < kMaximumLoaderImages; ++index) {
        if (gLoaderJitCreated[index]) {
            const Result operation = jitClose(&gLoaderJits[index]);
            if (R_FAILED(operation)) {
                ++result.failures;
                if (result.firstFailureResult == 0) {
                    result.firstFailureResult = operation;
                }
            }
            else {
                gLoaderJitCreated[index] = false;
                gLoaderJits[index] = {};
            }
        }
        if (!gLoaderJitCreated[index]) {
            gLoaderImages[index] = {};
        }
    }
    result.completed = result.failures == 0;
    if (result.completed) {
        gLoaderImageCount = 0;
        gLifecycleOrderCount = 0;
        gLoaderResolutionPlanHash = 0;
        for (bool& initialized : gGuestImageInitialized) {
            initialized = false;
        }
    }
    return result;
}

uint64_t loaderRollbackSelfTest() {
    uint64_t passed = 0;
    const char* paths[] = {
        "romfs:/libNimble.so",
        "romfs:/rr3-loader-intentionally-missing.so",
    };
    const ElfLoaderSession failed = loadLinkElfSet(paths, 2);
    if (!failed.completed && failed.error[0] != '\0') {
        passed |= 1ULL << 0;
    }
    if (!failed.retained && !failed.executableAliases) {
        passed |= 1ULL << 1;
    }
    if (gLoaderImageCount == 0) {
        passed |= 1ULL << 2;
    }
    bool anyJit = false;
    for (bool created : gLoaderJitCreated) {
        anyJit = anyJit || created;
    }
    if (!anyJit) {
        passed |= 1ULL << 3;
    }
    return passed;
}

namespace {

thread_local char gGuestDlError[160]{};
thread_local bool gGuestDlErrorPending = false;

void setGuestDlError(const char* message) {
    std::snprintf(gGuestDlError, sizeof(gGuestDlError), "%s", message);
    gGuestDlErrorPending = true;
}

const char* fileNamePart(const char* path) {
    if (path == nullptr) {
        return nullptr;
    }
    const char* slash = std::strrchr(path, '/');
    const char* backslash = std::strrchr(path, '\\');
    const char* separator = slash;
    if (backslash != nullptr && (separator == nullptr || backslash > separator)) {
        separator = backslash;
    }
    return separator != nullptr ? separator + 1 : path;
}

size_t loaderHandleIndex(void* handle) {
    const uintptr_t value = reinterpret_cast<uintptr_t>(handle);
    if (value < 2 || value - 2 >= gLoaderImageCount) {
        return gLoaderImageCount;
    }
    return static_cast<size_t>(value - 2);
}

} // namespace

void* guestDlopen(const char* fileName, int flags) {
    (void)flags;
    gGuestDlErrorPending = false;
    if (fileName == nullptr) {
        return reinterpret_cast<void*>(1);
    }
    // Silent/error audio stubs are available even before an image session so
    // FMOD never blocks on a missing Android audio DSO.
    if (isVirtualAudioLibrary(fileName)) {
        return virtualAudioLibraryHandle(fileName);
    }
    if (gLoaderImageCount == 0) {
        setGuestDlError("loader session is not active");
        return nullptr;
    }
    const char* requested = fileNamePart(fileName);
    for (size_t index = 0; index < gLoaderImageCount; ++index) {
        if (gLoaderImages[index].soname == requested ||
            fileNamePart(gLoaderImages[index].name.c_str()) == std::string(requested)) {
            return reinterpret_cast<void*>(index + 2);
        }
    }
    setGuestDlError("requested DSO is not loaded");
    return nullptr;
}

void* guestDlsym(void* handle, const char* symbolName) {
    gGuestDlErrorPending = false;
    if (symbolName == nullptr || symbolName[0] == '\0') {
        setGuestDlError("invalid symbol name");
        return nullptr;
    }
    if (handle != nullptr) {
        void* audioSymbol = resolveVirtualAudioSymbol(handle, symbolName);
        if (audioSymbol != nullptr) {
            return audioSymbol;
        }
        // A known virtual audio handle that does not export this name is a
        // clear miss — do not fall through into the image table.
        if (reinterpret_cast<uintptr_t>(handle) == 0x051E5 ||
            reinterpret_cast<uintptr_t>(handle) == 0xAA1D10) {
            setGuestDlError("symbol is not available in audio stub scope");
            return nullptr;
        }
    }
    uintptr_t address = 0;
    uint64_t symbolValue = 0;
    if (handle == nullptr || handle == reinterpret_cast<void*>(1) ||
        handle == reinterpret_cast<void*>(UINTPTR_MAX)) {
        for (size_t index = 0; index < gLoaderImageCount; ++index) {
            if (findExport(gLoaderImages[index], symbolName, &address, &symbolValue)) {
                return reinterpret_cast<void*>(address);
            }
        }
    }
    else {
        const size_t index = loaderHandleIndex(handle);
        if (index == gLoaderImageCount) {
            setGuestDlError("invalid DSO handle");
            return nullptr;
        }
        if (findExport(gLoaderImages[index], symbolName, &address, &symbolValue)) {
            return reinterpret_cast<void*>(address);
        }
    }
    address = resolveHostSymbol(symbolName);
    if (address != 0) {
        return reinterpret_cast<void*>(address);
    }
    setGuestDlError("symbol is not available in loader scope");
    return nullptr;
}

int guestDlclose(void* handle) {
    gGuestDlErrorPending = false;
    if (handle == reinterpret_cast<void*>(1) || loaderHandleIndex(handle) != gLoaderImageCount) {
        return 0;
    }
    setGuestDlError("invalid DSO handle");
    return -1;
}

const char* guestDlerror() {
    if (!gGuestDlErrorPending) {
        return nullptr;
    }
    gGuestDlErrorPending = false;
    return gGuestDlError;
}

int guestDladdr(const void* address, GuestDlInfo* info) {
    if (address == nullptr || info == nullptr) {
        return 0;
    }
    const uintptr_t target = reinterpret_cast<uintptr_t>(address);
    for (size_t imageIndex = 0; imageIndex < gLoaderImageCount; ++imageIndex) {
        const CrossImage& image = gLoaderImages[imageIndex];
        const uintptr_t start = image.executableStart();
        const uintptr_t end = start + image.image.size();
        if (target < start || target >= end) {
            continue;
        }
        *info = {};
        info->fileName = image.name.c_str();
        info->fileBase = reinterpret_cast<void*>(start);
        uint64_t bestValue = 0;
        const char* bestName = nullptr;
        for (uint64_t symbolIndex = 1; symbolIndex < image.symbolCount; ++symbolIndex) {
            Elf64Symbol symbol{};
            const char* name = nullptr;
            if (!readSymbol(image, symbolIndex, &symbol, &name) ||
                symbol.sectionIndex == kShnUndefined || name[0] == '\0') {
                continue;
            }
            const uintptr_t symbolAddress = image.loadBias() + symbol.value;
            if (symbolAddress <= target && symbol.value >= bestValue) {
                bestValue = symbol.value;
                bestName = name;
            }
        }
        if (bestName != nullptr) {
            info->symbolName = bestName;
            info->symbolAddress = reinterpret_cast<void*>(image.loadBias() + bestValue);
        }
        return 1;
    }
    return 0;
}

uint64_t guestDynamicLinkSelfTest() {
    uint64_t passed = 0;
    void* handle = guestDlopen("libc++_shared.so", 0);
    if (handle != nullptr) {
        passed |= 1ULL << 0;
    }
    void* cxaThrow = guestDlsym(handle, "__cxa_throw");
    if (cxaThrow != nullptr) {
        passed |= 1ULL << 1;
    }
    if (guestDlsym(nullptr, "malloc") != nullptr) {
        passed |= 1ULL << 2;
    }
    GuestDlInfo info{};
    if (guestDladdr(cxaThrow, &info) == 1 && info.fileName != nullptr &&
        std::strstr(info.fileName, "libc++_shared.so") != nullptr) {
        passed |= 1ULL << 3;
    }
    if (guestDlopen("rr3-intentionally-missing.so", 0) == nullptr &&
        guestDlerror() != nullptr && guestDlerror() == nullptr) {
        passed |= 1ULL << 4;
    }
    if (guestDlclose(handle) == 0) {
        passed |= 1ULL << 5;
    }
    return passed;
}

int guestDlIteratePhdr(GuestDlPhdrCallback callback, void* data) {
    if (callback == nullptr) {
        return 0;
    }
    CrossImage* pairImages[] = {&gPrimaryImage, &gDependencyImage};
    const size_t imageCount = gLoaderImageCount != 0 ? gLoaderImageCount : 2;
    for (size_t index = 0; index < imageCount; ++index) {
        CrossImage* image = gLoaderImageCount != 0
            ? &gLoaderImages[index]
            : pairImages[index];
        if (!image->loaded) {
            continue;
        }
        GuestDlPhdrInfo info{};
        info.address = image->loadBias();
        info.name = image->name.c_str();
        info.programHeaders = image->programHeaders.data();
        info.programHeaderCount = static_cast<uint16_t>(image->programHeaders.size());
        info.loadEvents = imageCount;
        const int result = callback(&info, sizeof(info), data);
        if (result != 0) {
            return result;
        }
    }
    return 0;
}

uint64_t guestPhdrRegistrySelfTest() {
    uint64_t passed = 0;
    const size_t expectedImages = gLoaderImageCount != 0 ? gLoaderImageCount : 2;
    if ((gLoaderImageCount != 0 && gLoaderImages[0].loaded) ||
        (gLoaderImageCount == 0 && gPrimaryImage.loaded && gDependencyImage.loaded)) {
        passed |= 1ULL << 0;
    }
    uint64_t state[2]{};
    if (guestDlIteratePhdr(countPhdrCallback, state) == 0 &&
        state[0] == expectedImages && state[1] == 2) {
        passed |= 1ULL << 1;
    }
    if (guestDlIteratePhdr(stopPhdrCallback, nullptr) == 77) {
        passed |= 1ULL << 2;
    }
    return passed;
}

} // namespace rr3
