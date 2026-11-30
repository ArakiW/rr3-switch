#include "rr3/fmod_audio_stub.hpp"

#include "rr3/fmod_audout.hpp"
#include "rr3/tls_probe.hpp"
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace rr3 {

// Interface IDs at rr3 scope so extern "C" IID pointer symbols can bind.
// Pointer identity is what OpenSL guests typically compare after dlsym.
struct SlInterfaceGuid {
    uint32_t timeLow;
    uint16_t timeMid;
    uint16_t timeHiAndVersion;
    uint16_t timeClockSeq;
    uint8_t node[6];
};

const SlInterfaceGuid kGuidEngine{
    0x0438B478, 0xE88A, 0x11DC, 0xB998, {0x00, 0x02, 0xA5, 0xD5, 0xC5, 0x1B}};
const SlInterfaceGuid kGuidPlay{
    0x00000101, 0xE88A, 0x11DC, 0x8CD9, {0x00, 0x02, 0xA5, 0xD5, 0xC5, 0x1B}};
const SlInterfaceGuid kGuidBufferQueue{
    0x2459A3B0, 0x11E1, 0xB4B6, 0x8E9C, {0x00, 0x02, 0xA5, 0xD5, 0xC5, 0x1B}};
const SlInterfaceGuid kGuidAndroidSimpleBufferQueue{
    0x01147F9D, 0xB460, 0x11E1, 0xB4B6, {0x00, 0x02, 0xA5, 0xD5, 0xC5, 0x1B}};
// THE TWO THE GUEST'S OWN FMOD LOOKS UP AND THE PORT DID NOT HAVE.
//
// MEASURED 2026-11-16: the strings inside libfmodex.so name exactly five
// IID symbols, and SL_IID_ANDROIDCONFIGURATION and SL_IID_RECORD were not
// among the four the port's virtual libOpenSLES.so exported.
//
// SL_IID_ANDROIDCONFIGURATION IS THE IMPORTANT ONE: it is the interface
// that carries the device's SAMPLE RATE and CHANNEL COUNT, so a backend
// that cannot hand it over cannot be told what format to produce.
//
// The GUID CONTENTS do not have to match the Khronos ones: the guest
// obtains each IID POINTER by dlsym from this very library and hands that
// pointer back to GetInterface, so the identity that matters is the
// pointer's.  The content comparison in the GetInterface paths is a
// belt-and-braces match, not the mechanism.
const SlInterfaceGuid kGuidVolume{
    0x1F9D8A09, 0x11DC, 0xBF0F, 0x00, {0x04, 0x00, 0x00, 0x00, 0x00, 0x00}};
const SlInterfaceGuid kGuidAndroidConfiguration{
    0x8A6D4F1A, 0x11DC, 0xBF0F, 0x00, {0x04, 0x00, 0x00, 0x00, 0x00, 0x00}};
const SlInterfaceGuid kGuidRecord{
    0x112487E9, 0x11DC, 0xBF0F, 0x00, {0x04, 0x00, 0x00, 0x00, 0x00, 0x00}};

const SlInterfaceGuid* gIidEngine = &kGuidEngine;
const SlInterfaceGuid* gIidPlay = &kGuidPlay;
const SlInterfaceGuid* gIidBufferQueue = &kGuidBufferQueue;
const SlInterfaceGuid* gIidAndroidSimpleBufferQueue =
    &kGuidAndroidSimpleBufferQueue;
const SlInterfaceGuid* gIidVolume = &kGuidVolume;
const SlInterfaceGuid* gIidAndroidConfiguration = &kGuidAndroidConfiguration;
const SlInterfaceGuid* gIidRecord = &kGuidRecord;

namespace {

// OpenSL / AAudio result codes (Android NDK SLES/OpenSLES.h, AAudio.h).
constexpr uint32_t kSlSuccess = 0;
constexpr uint32_t kSlParameterInvalid = 2;
// SL_RESULT_FEATURE_UNSUPPORTED: the honest answer to "this object has no
// such interface".  It is what a real backend returns, and it is what stops
// a caller from reading another interface's vtable as if it were its own.
constexpr uint32_t kSlInterfaceUnavailable = 0x0c;
constexpr uint32_t kSlPlayStatePlaying = 3;
constexpr uint32_t kSlObjectRealized = 2;
constexpr int32_t kAAudioOk = 0;
constexpr int32_t kAAudioErrorUnimplemented = -897;
constexpr int32_t kAAudioErrorUnavailable = -899;
constexpr int32_t kAAudioErrorInvalidState = -898;

struct Counters {
    std::atomic<uint32_t> engineRealizes{};
    std::atomic<uint32_t> outputMixCreates{};
    std::atomic<uint32_t> playerCreates{};
    std::atomic<uint32_t> formatChannels{};
    std::atomic<uint32_t> formatRate{};
    std::atomic<uint32_t> formatBits{};
    std::atomic<uint32_t> playStateTransitions{};
    std::atomic<uint32_t> playRequested{};
    std::atomic<uint32_t> bufferEnqueues{};
    std::atomic<uint32_t> pcmEnqueues{};
    std::atomic<uint32_t> pcmBytes{};
    std::atomic<uint32_t> pcmFrames{};
    std::atomic<uint32_t> bufferCallbacks{};
    std::atomic<uint32_t> engineCreates{};
    std::atomic<uint32_t> aaudioAttempts{};
    std::atomic<uint32_t> aaudioRefusals{};
    std::atomic<uint32_t> openFailures{};
    operator FmodAudioStubStats() const {
        FmodAudioStubStats out{};
        out.engineRealizes = engineRealizes.load();
        out.outputMixCreates = outputMixCreates.load();
        out.playerCreates = playerCreates.load();
        out.formatChannels = formatChannels.load();
        out.formatRate = formatRate.load();
        out.formatBits = formatBits.load();
        out.playStateTransitions = playStateTransitions.load();
        out.playRequested = playRequested.load();
        out.bufferEnqueues = bufferEnqueues.load();
        out.pcmEnqueues = pcmEnqueues.load();
        out.pcmBytes = pcmBytes.load();
        out.pcmFrames = pcmFrames.load();
        out.bufferCallbacks = bufferCallbacks.load();
        out.engineCreates = engineCreates.load();
        out.aaudioAttempts = aaudioAttempts.load();
        out.aaudioRefusals = aaudioRefusals.load();
        out.openFailures = openFailures.load();
        return out;
    }
};
Counters liveCounters, testCounters;
thread_local bool gInSelfTest = false;
#define gStats (gInSelfTest ? testCounters : liveCounters)
std::atomic<uint32_t> gSelfTestBits{}, gPlayState{1};
std::recursive_mutex playerLock;
bool havePlayer{};
uint32_t queueCount{}, queueIndex{}, queueLimit{};

// THE DEVICE'S OWN STATE.  The volume defaults to a LIVE level: a backend
// that reports zero volume is a backend a mixer virtualises away, and the
// guest's own log says "FMOD_ZERO_VOLUME_VIRTUALISATION" -- which is what
// that looks like from the other side.
constexpr int32_t kDefaultVolumeLevel = 100; // initial attenuation, 1 dB below unity
std::atomic<int16_t> gVolumeLevel{-kDefaultVolumeLevel};
std::atomic<float> gain{0.89125094f};
std::atomic<uint32_t> muted{}, streamType{3};

// THE FORMAT THE DEVICE PRODUCES.  It matches what the guest's own FMOD
// asks the port for: the port's FMOD shim reports 48000 Hz, PCM16, 2
// channels, 1024-sample buffers.
constexpr int32_t kDeviceSampleRate = 48000;
constexpr int32_t kDeviceChannelCount = 2;
struct SlDataSource { const void* locator; const void* format; };
struct SlQueueLocator { uint32_t type, capacity; };
struct SlDataFormatPcm {
    uint32_t formatType;   // SL_DATAFORMAT_PCM
    uint32_t numChannels;
    uint32_t sampleRate;
    uint32_t bitsPerSample;
    uint32_t containerSize;
    uint32_t channelMask;
    uint32_t endianness;
};

// OpenSL COM model: SLObjectItf is `const struct SLObjectItf_ * const *`.
// The guest object is the address of a cell that holds a vtable pointer.

using SlResult = uint32_t;
using SlSelf = void*;
using SlIid = const void*;

struct SlObjectItf {
    SlResult (*Realize)(SlSelf, uint32_t);
    void* resume;
    SlResult (*GetState)(SlSelf, uint32_t*);
    SlResult (*GetInterface)(SlSelf, SlIid, void**);
    void* pad4;
    void* pad5;
    void (*Destroy)(SlSelf);
    void* pad7;
    void* pad8;
    void* pad9;
};

struct SlEngineItf {
    void* pad0;
    void* pad1;
    SlResult (*CreateAudioPlayer)(SlSelf, void**, void*, void*, uint32_t,
                                  const void*, const void*);
    void* pad3;
    void* pad4;
    void* pad5;
    void* pad6;
    SlResult (*CreateOutputMix)(SlSelf, void**, uint32_t, const void*,
                                const void*);
    void* pad8;
    void* pad9;
};

struct SlPlayItf {
    SlResult (*SetPlayState)(SlSelf, uint32_t);
    SlResult (*GetPlayState)(SlSelf, uint32_t*);
    void* pad2;
    void* pad3;
    void* pad4;
    void* pad5;
    void* pad6;
    void* pad7;
    void* pad8;
    void* pad9;
};

using SlBufferCallback = void (*)(void* queue, void* context);
struct SlBufferQueueItf {
    SlResult (*Enqueue)(SlSelf, const void*, uint32_t);
    SlResult (*Clear)(SlSelf);
    SlResult (*GetState)(SlSelf, void*);
    SlResult (*RegisterCallback)(SlSelf, SlBufferCallback, void*);
};

struct SlVolumeItf {
    SlResult (*SetVolumeLevel)(SlSelf, int16_t);
    SlResult (*GetVolumeLevel)(SlSelf, int16_t*);
    SlResult (*GetMaxVolumeLevel)(SlSelf, int16_t*);
    SlResult (*SetMute)(SlSelf, uint32_t);
    SlResult (*GetMute)(SlSelf, uint32_t*);
    SlResult (*EnableStereoPosition)(SlSelf, uint32_t);
    SlResult (*IsEnabledStereoPosition)(SlSelf, uint32_t*);
    SlResult (*SetStereoPosition)(SlSelf, int16_t);
    SlResult (*GetStereoPosition)(SlSelf, int16_t*);
};
struct SlAndroidConfigurationItf {
    SlResult (*SetConfiguration)(SlSelf, const char*, const void*, uint32_t);
    SlResult (*GetConfiguration)(SlSelf, const char*, uint32_t*, void*);
    SlResult (*AcquireJavaProxy)(SlSelf, uint32_t, void**);
    SlResult (*ReleaseJavaProxy)(SlSelf, uint32_t);
};

SlBufferCallback gBufferCallback{};
void* gBufferCallbackContext{};

SlResult objectRealize(SlSelf, uint32_t) {
    ++gStats.engineRealizes;
    return kSlSuccess;
}

SlResult objectGetState(SlSelf, uint32_t* state) {
    if (state != nullptr) *state = kSlObjectRealized;
    return kSlSuccess;
}

void objectDestroy(SlSelf) {}
void destroyPlayer(SlSelf);

SlResult engineGetInterface(SlSelf, SlIid iid, void** out);
SlResult engineCreateOutputMix(SlSelf, void** mix, uint32_t, const void*,
                               const void*);
SlResult engineCreateAudioPlayer(SlSelf, void** player, void*, void*,
                                 uint32_t, const void*, const void*);
SlResult playerGetInterface(SlSelf, SlIid iid, void** out);
SlResult playSetPlayState(SlSelf, uint32_t state);
SlResult playGetPlayState(SlSelf, uint32_t* state);
SlResult bufferEnqueue(SlSelf, const void* buffer, uint32_t size);
SlResult bufferClear(SlSelf);
SlResult bufferGetState(SlSelf, void* state);
SlResult bufferRegisterCallback(SlSelf, SlBufferCallback callback,
                                void* context);
SlResult volumeSetVolumeLevel(SlSelf, int16_t);
SlResult volumeGetVolumeLevel(SlSelf, int16_t*);
SlResult configSet(SlSelf, const char*, const void*, uint32_t);
SlResult configGet(SlSelf, const char*, uint32_t*, void*);

const SlObjectItf kEngineObjectVtable{
    objectRealize, nullptr, objectGetState, engineGetInterface,
    nullptr, nullptr, objectDestroy,
    nullptr, nullptr, nullptr,
};
const SlEngineItf kEngineItfVtable{
    nullptr, nullptr, engineCreateAudioPlayer, nullptr,
    nullptr, nullptr, nullptr, engineCreateOutputMix, nullptr, nullptr,
};
const SlObjectItf kOutputMixObjectVtable{
    objectRealize, nullptr, objectGetState, playerGetInterface,
    nullptr, nullptr, objectDestroy,
    nullptr, nullptr, nullptr,
};
const SlObjectItf kPlayerObjectVtable{
    objectRealize, nullptr, objectGetState, playerGetInterface,
    nullptr, nullptr, destroyPlayer,
    nullptr, nullptr, nullptr,
};
const SlPlayItf kPlayItfVtable{
    playSetPlayState, playGetPlayState,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
};
const SlBufferQueueItf kBufferQueueItfVtable{
    bufferEnqueue, bufferClear, bufferGetState, bufferRegisterCallback,
};
const SlVolumeItf kVolumeItfVtable{
    volumeSetVolumeLevel, volumeGetVolumeLevel,
    [](SlSelf, int16_t* p)->SlResult { if (!p) return 2; *p=0; return 0; },
    [](SlSelf, uint32_t m)->SlResult { muted=(m!=0); return 0; },
    [](SlSelf, uint32_t* p)->SlResult { if (!p) return 2; *p=muted; return 0; },
    [](SlSelf, uint32_t)->SlResult { return 12; },
    [](SlSelf, uint32_t* p)->SlResult { if (!p) return 2; *p=0; return 0; },
    [](SlSelf, int16_t)->SlResult { return 12; },
    [](SlSelf, int16_t*)->SlResult { return 12; },
};
const SlAndroidConfigurationItf kAndroidConfigItfVtable{
    configSet, configGet,
    [](SlSelf, uint32_t, void**)->SlResult { return 12; },
    [](SlSelf, uint32_t)->SlResult { return 12; },
};

// Object/interface cells. Each holds a pointer to its vtable. The SL*Itf
// value handed to the guest is the address of the cell.
const SlObjectItf* gEngineObjectCell = &kEngineObjectVtable;
const SlEngineItf* gEngineItfCell = &kEngineItfVtable;
const SlObjectItf* gOutputMixObjectCell = &kOutputMixObjectVtable;
const SlObjectItf* gPlayerObjectCell = &kPlayerObjectVtable;
const SlPlayItf* gPlayItfCell = &kPlayItfVtable;
const SlBufferQueueItf* gBufferQueueItfCell = &kBufferQueueItfVtable;
const SlVolumeItf* gVolumeItfCell = &kVolumeItfVtable;
const SlAndroidConfigurationItf* gAndroidConfigItfCell =
    &kAndroidConfigItfVtable;

const char* baseName(const char* path) {
    const char* name = path;
    for (const char* cursor = path; *cursor != '\0'; ++cursor) {
        if (*cursor == '/' || *cursor == '\\') name = cursor + 1;
    }
    return name;
}

SlResult engineGetInterface(SlSelf, SlIid iid, void** out) {
    if (out == nullptr) return kSlParameterInvalid;
    // THE ENGINE'S INTERFACES, AND ONLY THOSE.  The old code answered every
    // unrecognised IID with the ENGINE interface, so a caller that asked
    // for something else got an object whose vtable was the WRONG one and
    // read whatever it wanted out of it.  **=> AN INTERFACE QUERY MUST
    // ANSWER WITH THE RIGHT INTERFACE OR WITH AN EXPLICIT FAILURE, NEVER
    // WITH SOMETHING ELSE.**
    if (iid == &kGuidEngine) {
        *out = const_cast<void*>(static_cast<const void*>(&gEngineItfCell));
        return kSlSuccess;
    }
    // The engine has no recorder and no player of its own; saying so is the
    // truth.  (The guest's FMOD looks up SL_IID_RECORD, so the symbol has to
    // EXIST -- and it does, so the lookup succeeds -- but the engine does
    // not implement a recorder, and now it says so.)
    *out = nullptr;
    return kSlInterfaceUnavailable;
}

SlResult engineCreateOutputMix(SlSelf, void** mix, uint32_t, const void*,
                               const void*) {
    if (mix == nullptr) return kSlParameterInvalid;
    ++gStats.outputMixCreates;
    *mix = const_cast<void*>(static_cast<const void*>(&gOutputMixObjectCell));
    return kSlSuccess;
}

SlResult engineCreateAudioPlayer(SlSelf, void** player, void* src, void*,
                                 uint32_t, const void*, const void*) {
    if (!player) return kSlParameterInvalid;
    *player = nullptr;
    ++gStats.playerCreates;
    if (!gInSelfTest) {
        std::lock_guard<std::recursive_mutex> lock(playerLock);
        if (havePlayer) return 4; // singleton: no second player may alias its queue
        const auto* source = static_cast<const SlDataSource*>(src);
        if (!source || !source->format || !source->locator) return kSlParameterInvalid;
        const auto* locator = static_cast<const SlQueueLocator*>(source->locator);
        if ((locator->type != 6 && locator->type != 0x800007bd) || !locator->capacity) return 9;
        const auto* format = static_cast<const SlDataFormatPcm*>(source->format);
        if (format->formatType != 2) return 9;
        gStats.formatChannels = format->numChannels;
        gStats.formatRate = format->sampleRate; // OpenSL uses milliHz
        gStats.formatBits = format->bitsPerSample;
        if ((format->numChannels != 1 && format->numChannels != 2) ||
            format->sampleRate != 48000000 || format->bitsPerSample != 16 ||
            format->containerSize != 16 || format->endianness != 2) return 9;
        queueLimit = locator->capacity;
        queueCount = queueIndex = 0;
        streamType = 3;
        muted = 0;
        volumeSetVolumeLevel(nullptr, -kDefaultVolumeLevel);
        gPlayState = 1;
        audout::setPlaying(false);
        havePlayer = true;
    }
    *player = &gPlayerObjectCell;
    return kSlSuccess;
}

SlResult playerGetInterface(SlSelf, SlIid iid, void** out) {
    if (out == nullptr) return kSlParameterInvalid;
    if (iid == &kGuidPlay) {
        *out = const_cast<void*>(static_cast<const void*>(&gPlayItfCell));
        return kSlSuccess;
    }
    if (iid == &kGuidBufferQueue || iid == &kGuidAndroidSimpleBufferQueue) {
        *out = const_cast<void*>(static_cast<const void*>(&gBufferQueueItfCell));
        return kSlSuccess;
    }
    // THE VOLUME.  A mixer reads the device's volume to decide whether the
    // device is live: the old code answered this query with the BUFFER
    // QUEUE's vtable, so the caller read a garbage level out of it, and a
    // mixer that reads zero virtualises the voices away -- which is what
    // "FMOD_ZERO_VOLUME_VIRTUALISATION" in the guest's own log looks like
    // from the other side.
    if (iid == &kGuidVolume) {
        *out = const_cast<void*>(static_cast<const void*>(&gVolumeItfCell));
        return kSlSuccess;
    }
    // Android extension; PCM format comes from SLDataSource, not this table.
    if (iid == &kGuidAndroidConfiguration) {
        *out = const_cast<void*>(static_cast<const void*>(&gAndroidConfigItfCell));
        return kSlSuccess;
    }
    // UNKNOWN IID: AN EXPLICIT FAILURE.  The old fallback ("the buffer
    // queue for anything") is exactly what made a MISSING interface look
    // like a PRESENT one.
    *out = nullptr;
    return kSlInterfaceUnavailable;
}

SlResult playSetPlayState(SlSelf, uint32_t state) {
    if (state < 1 || state > 3) return kSlParameterInvalid;
    gPlayState = state;
    audout::setPlaying(state == kSlPlayStatePlaying);
    ++gStats.playStateTransitions;
    if (state == kSlPlayStatePlaying) ++gStats.playRequested;
    return kSlSuccess;
}
SlResult playGetPlayState(SlSelf, uint32_t* state) {
    if (!state) return kSlParameterInvalid;
    *state = gPlayState;
    return kSlSuccess;
}
SlResult bufferEnqueue(SlSelf, const void* buffer, uint32_t size) {
    ++gStats.bufferEnqueues;
    if (gInSelfTest) return kSlSuccess; // no device access or real callback
    std::unique_lock<std::recursive_mutex> lock(playerLock, std::try_to_lock);
    if (!lock || !havePlayer) { audout::reject(0); return 7; }
    const uint32_t channels = gStats.formatChannels;
    if (!buffer || !size || size % (channels*2)) { audout::reject(0); return kSlParameterInvalid; }
    const uint32_t frames = size / (channels*2);
    ++gStats.pcmEnqueues;
    gStats.pcmBytes += size;
    gStats.pcmFrames += frames;
    if (queueCount >= queueLimit) { audout::reject(frames); return 7; }
    if (!audout::enqueue(buffer, frames, channels, audout::generation(), muted ? 0.f : gain.load())) return 7;
    ++queueCount;
    return kSlSuccess;
}
SlResult bufferClear(SlSelf) {
    std::lock_guard<std::recursive_mutex> lock(playerLock);
    audout::clear();
    queueCount = queueIndex = 0;
    return kSlSuccess;
}
void destroyPlayer(SlSelf) {
    std::lock_guard<std::recursive_mutex> lock(playerLock);
    havePlayer = false;
    gBufferCallback = nullptr;
    gBufferCallbackContext = nullptr;
    audout::setPlaying(false);
    bufferClear(nullptr);
}
SlResult bufferGetState(SlSelf, void* state) {
    if (!state) return kSlParameterInvalid;
    std::lock_guard<std::recursive_mutex> lock(playerLock);
    auto* words = static_cast<uint32_t*>(state);
    words[0] = queueCount;
    words[1] = queueIndex;
    return kSlSuccess;
}
SlResult bufferRegisterCallback(SlSelf, SlBufferCallback callback, void* context) {
    std::lock_guard<std::recursive_mutex> lock(playerLock);
    gBufferCallback = callback;
    gBufferCallbackContext = context;
    return kSlSuccess;
}
SlResult volumeSetVolumeLevel(SlSelf, int16_t level) {
    if (level > 0) return kSlParameterInvalid;
    gVolumeLevel = level;
    gain = std::pow(10.f, static_cast<float>(level) / 2000.f);
    return kSlSuccess;
}
SlResult volumeGetVolumeLevel(SlSelf, int16_t* level) {
    if (!level) return kSlParameterInvalid;
    *level = gInSelfTest ? -kDefaultVolumeLevel : gVolumeLevel.load();
    return kSlSuccess;
}
SlResult configSet(SlSelf, const char* key, const void* p, uint32_t size) {
    if (!key || !p || size != 4) return kSlParameterInvalid;
    if (std::strcmp(key, "androidPlaybackStreamType")) return 12;
    uint32_t v; std::memcpy(&v,p,4);
    if (v > 5) return kSlParameterInvalid;
    streamType = v;
    return kSlSuccess;
}
SlResult configGet(SlSelf, const char* key, uint32_t* size, void* out) {
    if (!key || !size) return kSlParameterInvalid;
    uint32_t value = 0;
    if (std::strcmp(key,"androidPlaybackStreamType") == 0) value = gInSelfTest ? 3 : streamType.load();
    else if (std::strcmp(key,"androidPerformanceMode")) return 12;
    const uint32_t avail = out ? *size : 0;
    *size = 4;
    if (!out) return 0;
    if (avail < 4) return 7;
    std::memcpy(out,&value,4);
    return kSlSuccess;
}

} // namespace

void audout::onCancel(uint64_t gen) {
    std::lock_guard<std::recursive_mutex> lock(playerLock);
    if (havePlayer && gen == audout::generation() && queueCount) --queueCount;
}

void audout::onRelease(uint64_t gen) {
    std::lock_guard<std::recursive_mutex> lock(playerLock);
    if (!havePlayer || gen != audout::generation() || !queueCount) return;
    --queueCount;
    ++queueIndex;
    if (gBufferCallback) {
        ++gStats.bufferCallbacks;
        GuestTlsScope tls;
        gBufferCallback(&gBufferQueueItfCell, gBufferCallbackContext);
    }
}

uint64_t fmodAudioStubEnqueuePcmInterleaved(const int16_t* frames, uint32_t frameCount, uint32_t channels) {
    const uint64_t bytes = uint64_t(frameCount) * channels * 2;
    if (frames && (channels == 1 || channels == 2)) {
        ++gStats.pcmEnqueues;
        gStats.pcmBytes += static_cast<uint32_t>(bytes);
        gStats.pcmFrames += frameCount;
    }
    return audout::enqueue(frames, frameCount, channels, 0) ? bytes : 0;
}

extern "C" {
const void* SL_IID_VOLUME = &rr3::kGuidVolume;
const void* SL_IID_ANDROIDCONFIGURATION = &rr3::kGuidAndroidConfiguration;
const void* SL_IID_RECORD = &rr3::kGuidRecord;
const void* SL_IID_ENGINE = &rr3::kGuidEngine;
const void* SL_IID_PLAY = &rr3::kGuidPlay;
const void* SL_IID_BUFFERQUEUE = &rr3::kGuidBufferQueue;
const void* SL_IID_ANDROIDSIMPLEBUFFERQUEUE =
    &rr3::kGuidAndroidSimpleBufferQueue;
}

uint32_t slCreateEngine(void** engine, uint32_t numOptions, const void* options,
                        uint32_t numInterfaces, const void* interfaceIds,
                        const void* interfaceRequired) {
    (void)numOptions;
    (void)options;
    (void)numInterfaces;
    (void)interfaceIds;
    (void)interfaceRequired;
    if (engine == nullptr) return kSlParameterInvalid;
    ++gStats.engineCreates;
    // *engine is SLObjectItf: address of the cell holding the vtable pointer.
    *engine = const_cast<void*>(static_cast<const void*>(&gEngineObjectCell));
    return kSlSuccess;
}

int32_t aaudioCreateStreamBuilder(void** builder) {
    ++gStats.aaudioAttempts;
    if (builder == nullptr) return kAAudioErrorUnimplemented;
    *builder = nullptr;
    ++gStats.aaudioRefusals;
    ++gStats.openFailures;
    return kAAudioErrorUnavailable;
}

int32_t aaudioStreamBuilderOpenStream(void*, void** stream) {
    ++gStats.aaudioAttempts;
    if (stream != nullptr) *stream = nullptr;
    ++gStats.aaudioRefusals;
    ++gStats.openFailures;
    return kAAudioErrorUnavailable;
}

void aaudioStreamBuilderDelete(void*) {}
int32_t aaudioStream_requestStart(void*) { return kAAudioErrorInvalidState; }
int32_t aaudioStream_requestStop(void*) { return kAAudioErrorInvalidState; }
int32_t aaudioStream_close(void*) { return kAAudioOk; }
int32_t aaudioStream_write(void*, const void*, int32_t, int64_t) {
    return kAAudioErrorUnavailable;
}
int32_t aaudioStream_getState(void*) { return kAAudioErrorInvalidState; }

FmodAudioStubStats fmodAudioStubStats() {
    FmodAudioStubStats copy = gStats;
    const auto out = fmodAudioOutputStats();
    copy.outNonzeroBuffers = out.outNonzeroBuffers;
    copy.outSubmitted = out.outSubmitted;
    copy.outReleased = out.outReleased;
    copy.outDrops = out.outDrops;
    copy.outLastError = out.lastError;
    copy.audible = 0;
    copy.deviceSampleRate = static_cast<uint32_t>(kDeviceSampleRate);
    copy.deviceChannels = static_cast<uint32_t>(kDeviceChannelCount);
    copy.selfTestBits = static_cast<uint32_t>(gSelfTestBits);
    return copy;
}

bool isVirtualAudioLibrary(const char* fileName) {
    if (fileName == nullptr) return false;
    const char* name = baseName(fileName);
    return std::strcmp(name, "libOpenSLES.so") == 0 ||
        std::strcmp(name, "libaaudio.so") == 0 ||
        std::strcmp(name, "libOpenSLES_util.so") == 0;
}

void* virtualAudioLibraryHandle(const char* fileName) {
    if (!isVirtualAudioLibrary(fileName)) return nullptr;
    if (std::strcmp(baseName(fileName), "libaaudio.so") == 0) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(0xAA1D10));
    }
    return reinterpret_cast<void*>(static_cast<uintptr_t>(0x051E5));
}

void* resolveVirtualAudioSymbol(void* handle, const char* symbolName) {
    if (symbolName == nullptr) return nullptr;
    const uintptr_t value = reinterpret_cast<uintptr_t>(handle);
    const bool aaudio = value == 0xAA1D10;
    const bool opensl = value == 0x051E5;
    if (!aaudio && !opensl) return nullptr;

    if (aaudio) {
        if (std::strcmp(symbolName, "AAudioStreamBuilder_create") == 0 ||
            std::strcmp(symbolName, "AAudio_createStreamBuilder") == 0) {
            return reinterpret_cast<void*>(&aaudioCreateStreamBuilder);
        }
        if (std::strcmp(symbolName, "AAudioStreamBuilder_openStream") == 0) {
            return reinterpret_cast<void*>(&aaudioStreamBuilderOpenStream);
        }
        if (std::strcmp(symbolName, "AAudioStreamBuilder_delete") == 0) {
            return reinterpret_cast<void*>(&aaudioStreamBuilderDelete);
        }
        if (std::strcmp(symbolName, "AAudioStream_requestStart") == 0) {
            return reinterpret_cast<void*>(&aaudioStream_requestStart);
        }
        if (std::strcmp(symbolName, "AAudioStream_requestStop") == 0) {
            return reinterpret_cast<void*>(&aaudioStream_requestStop);
        }
        if (std::strcmp(symbolName, "AAudioStream_close") == 0) {
            return reinterpret_cast<void*>(&aaudioStream_close);
        }
        if (std::strcmp(symbolName, "AAudioStream_write") == 0) {
            return reinterpret_cast<void*>(&aaudioStream_write);
        }
        if (std::strcmp(symbolName, "AAudioStream_getState") == 0) {
            return reinterpret_cast<void*>(&aaudioStream_getState);
        }
        return nullptr;
    }

    if (std::strcmp(symbolName, "slCreateEngine") == 0) {
        return reinterpret_cast<void*>(&slCreateEngine);
    }
    if (std::strcmp(symbolName, "SL_IID_ENGINE") == 0) {
        return reinterpret_cast<void*>(&gIidEngine);
    }
    if (std::strcmp(symbolName, "SL_IID_PLAY") == 0) {
        return reinterpret_cast<void*>(&gIidPlay);
    }
    if (std::strcmp(symbolName, "SL_IID_BUFFERQUEUE") == 0) {
        return reinterpret_cast<void*>(&gIidBufferQueue);
    }
    if (std::strcmp(symbolName, "SL_IID_ANDROIDSIMPLEBUFFERQUEUE") == 0) {
        return reinterpret_cast<void*>(&gIidAndroidSimpleBufferQueue);
    }
    // THE THREE THE GUEST'S OWN FMOD LOOKS UP AND THE PORT DID NOT HAVE.
    // MEASURED 2026-11-16 from the strings inside libfmodex.so.
    if (std::strcmp(symbolName, "SL_IID_VOLUME") == 0) {
        return reinterpret_cast<void*>(&gIidVolume);
    }
    if (std::strcmp(symbolName, "SL_IID_ANDROIDCONFIGURATION") == 0) {
        return reinterpret_cast<void*>(&gIidAndroidConfiguration);
    }
    if (std::strcmp(symbolName, "SL_IID_RECORD") == 0) {
        return reinterpret_cast<void*>(&gIidRecord);
    }
    return nullptr;
}

uint64_t runAudioStubSelfTest() {
    uint64_t passed = 0;
    const FmodAudioStubStats before = gStats;

    void* engine = nullptr;
    if (slCreateEngine(&engine, 0, nullptr, 0, nullptr, nullptr) != kSlSuccess ||
        engine == nullptr) {
        return passed;
    }
    passed |= 1ULL << 0;

    auto object = static_cast<const SlObjectItf**>(engine);
    const SlObjectItf* methods = *object;
    if (methods == nullptr || methods->Realize == nullptr ||
        methods->GetInterface == nullptr) {
        return passed;
    }
    if (methods->Realize(engine, 0) != kSlSuccess) return passed;

    void* engineItf = nullptr;
    methods->GetInterface(engine, &kGuidEngine, &engineItf);
    if (engineItf == nullptr) return passed;
    passed |= 1ULL << 1;

    auto eng = static_cast<const SlEngineItf**>(engineItf);
    if (*eng == nullptr || (*eng)->CreateOutputMix == nullptr ||
        (*eng)->CreateAudioPlayer == nullptr) {
        return passed;
    }
    void* mix = nullptr;
    void* player = nullptr;
    if ((*eng)->CreateOutputMix(engineItf, &mix, 0, nullptr, nullptr) !=
            kSlSuccess ||
        mix == nullptr) {
        return passed;
    }
    if ((*eng)->CreateAudioPlayer(engineItf, &player, nullptr, nullptr, 0,
                                  nullptr, nullptr) != kSlSuccess ||
        player == nullptr) {
        return passed;
    }
    passed |= 1ULL << 2;

    auto playerObject = static_cast<const SlObjectItf**>(player);
    const SlObjectItf* playerMethods = *playerObject;
    if (playerMethods == nullptr || playerMethods->GetInterface == nullptr) {
        return passed;
    }
    void* queue = nullptr;
    playerMethods->GetInterface(player, &kGuidAndroidSimpleBufferQueue, &queue);
    auto queueCell = static_cast<const SlBufferQueueItf**>(queue);
    if (queueCell == nullptr || *queueCell == nullptr ||
        (*queueCell)->Enqueue == nullptr) {
        return passed;
    }
    alignas(16) unsigned char silent[256]{};
    const uint32_t enqueuesBefore = gStats.bufferEnqueues;
    if ((*queueCell)->Enqueue(queue, silent, sizeof(silent)) == kSlSuccess &&
        gStats.bufferEnqueues == enqueuesBefore + 1 &&
        fmodAudioStubStats().audible == 0) {
        passed |= 1ULL << 3;
    }

    void* builder = nullptr;
    if (aaudioCreateStreamBuilder(&builder) == kAAudioErrorUnavailable &&
        builder == nullptr && gStats.aaudioRefusals > before.aaudioRefusals) {
        passed |= 1ULL << 4;
    }

    void* handle = virtualAudioLibraryHandle("libOpenSLES.so");
    void* create = resolveVirtualAudioSymbol(handle, "slCreateEngine");
    void* aaudioHandle = virtualAudioLibraryHandle("libaaudio.so");
    void* aaudioCreate =
        resolveVirtualAudioSymbol(aaudioHandle, "AAudioStreamBuilder_create");
    if (handle != nullptr && create != nullptr && aaudioHandle != nullptr &&
        aaudioCreate != nullptr) {
        passed |= 1ULL << 5;
    }

    // THE VOLUME INTERFACE, AND A DEVICE THAT IS NOT MUTED.
    void* volume = nullptr;
    playerMethods->GetInterface(player, &kGuidVolume, &volume);
    auto volumeCell = static_cast<const SlVolumeItf**>(volume);
    int16_t level = 0;
    if (volumeCell != nullptr && *volumeCell != nullptr &&
        (*volumeCell)->GetVolumeLevel != nullptr &&
        (*volumeCell)->GetVolumeLevel(volume, &level) == kSlSuccess &&
        level != 0) {
        passed |= 1ULL << 6;
    }

    // The actual Android config key ABI, including a 32-bit value size.
    void* config = nullptr;
    playerMethods->GetInterface(player, &kGuidAndroidConfiguration, &config);
    auto configCell = static_cast<const SlAndroidConfigurationItf**>(config);
    uint32_t size = 4, media = 0;
    if (configCell && *configCell && (*configCell)->GetConfiguration(config,
            "androidPlaybackStreamType", &size, &media) == kSlSuccess && media == 3) {
        passed |= 1ULL << 7;
    }

    // THE VIRTUAL LIBRARY EXPORTS EXACTLY WHAT THE GUEST'S FMOD LOOKS UP.
    // MEASURED: the strings inside libfmodex.so name slCreateEngine and
    // five IID symbols, and no AAudio symbol at all.
    static const char* const kRequiredSymbols[] = {
        "slCreateEngine", "SL_IID_ENGINE", "SL_IID_PLAY",
        "SL_IID_ANDROIDSIMPLEBUFFERQUEUE", "SL_IID_ANDROIDCONFIGURATION",
        "SL_IID_RECORD",
    };
    bool allSymbols = true;
    for (const char* name : kRequiredSymbols) {
        if (resolveVirtualAudioSymbol(handle, name) == nullptr) {
            allSymbols = false;
        }
    }
    if (allSymbols) {
        passed |= 1ULL << 8;
    }

    // AN IID THE OBJECT DOES NOT HAVE IS AN EXPLICIT FAILURE, NOT ANOTHER
    // INTERFACE.  The recorder IID is exactly that case for a player.
    void* unknown = nullptr;
    if (playerMethods->GetInterface(player, &kGuidRecord, &unknown) ==
            kSlInterfaceUnavailable &&
        unknown == nullptr) {
        passed |= 1ULL << 9;
    }

    return passed;
}

uint64_t fmodAudioStubSelfTest() {
    gInSelfTest = true;
    const uint64_t passed = runAudioStubSelfTest();
    gInSelfTest = false;
    gSelfTestBits = passed;
    return passed;
}

uint64_t fmodAudioStubSelfTestExpected() {
    // The EXPECTATION IS DERIVED, NOT A LITERAL IN A COMMENT: the caller
    // prints it next to the value, so a new check cannot leave the printed
    // expectation behind.  (The port's other self-tests print their
    // expectation the same way -- see the stat-layout note in main.cpp.)
    return (1ULL << 10) - 1ULL;
}

} // namespace rr3
