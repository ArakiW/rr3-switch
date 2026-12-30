// Self-consistent FMOD Ex shim. See include/rr3/fmod_shim.hpp for the why.
//
// Symbol contract: the 52 undefined dynamic symbols in
// reverse/native/arm64/libRealRacing3.so are reproduced by declaring the real
// FMOD class/enum/struct names at global scope and letting g++ mangle them.
// Nothing here is hand-mangled; .build/fmod/verify_fmod_symbols.py diffs the
// built ELF's exports against `objdump -T`.
//
// Enum values are the published FMOD Ex constants. The two the guest actually
// branches on were read out of the guest binary and are marked GUEST-VERIFIED:
//   * open state       -- rr3+0xc056a4 tests `cmp w9, #0x0`, so any non-zero
//                        value is "ready" to this guest (READY == 3 is still
//                        the semantically correct one).
//   * channel callback -- the callback the guest registers at rr3+0xc0815c
//                        branches on `cbz w1` (rr3+0xc08178), i.e. only
//                        callback type 0 (END) does any work; every other
//                        value falls straight through to `return 0`.

#include "rr3/fmod_shim.hpp"

#include "rr3/recovery_guard.hpp"

#include "rr3/cas_sharpen.hpp"
#include "rr3/fmod_audio_stub.hpp"
#include "rr3/mp3_decoder.hpp"
#include <mutex>
#ifndef __SWITCH__
#include <thread>
#endif
#ifdef __SWITCH__
#include <switch.h>
#include "rr3/guest_filesystem.hpp"
#endif
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

// The VFS contract (guest_filesystem.hpp also pulls in libnx-only types).
#ifndef __SWITCH__
namespace rr3 { std::FILE* guestFopen(const char*, const char*); }
#endif

// FMOD's own version constant is not recoverable from the guest without
// running the real library, so the shim reports FMOD Ex 5.00 and logs the
// value it reported. If the game ever branches on it, the log line is where
// that shows up.
constexpr unsigned int kShimVersion = 0x00050000;

namespace {

constexpr unsigned int kMaxSounds = 1024;
constexpr unsigned int kMaxDsps = 1024;
constexpr unsigned int kMaxChannelGroups = 256;
constexpr unsigned int kMaxChannels = 1024;
constexpr unsigned int kMaxConnections = 2048;
constexpr unsigned int kMaxQueue = 1024;

// Serialize the shim's object pools, not guest code. libnx's native lock
// avoids the guest pthread bridge. Recursion is used for public API wrappers.
#ifdef __SWITCH__
struct NativeMutex {
    RMutex m{};
    void lock() { rmutexLock(&m); }
    void unlock() { rmutexUnlock(&m); }
    bool try_lock() { return rmutexTryLock(&m); }
};
#else
using NativeMutex=std::recursive_mutex;
#endif
struct StateMutex {
    NativeMutex native;
    unsigned depth{};
    void lock() { native.lock(); ++depth; }
    bool try_lock() { if (!native.try_lock()) return false; ++depth; return true; }
    void unlock() { --depth; native.unlock(); }
};
StateMutex stateMutex;
using StateGuard=std::lock_guard<StateMutex>;
struct OutsideStateLock {
    unsigned depth=stateMutex.depth;
    OutsideStateLock() { for(unsigned i=0;i<depth;++i) stateMutex.unlock(); }
    ~OutsideStateLock() { for(unsigned i=0;i<depth;++i) stateMutex.lock(); }
};

rr3::FmodShimStats gStats{};
// THE PORT'S OWN SELF-TEST IS NOT A GUEST READ.  The self-test asks
// getOpenState once, and that question must not be counted as the guest's.
static bool gCountOpenState = true;

// One System, as real FMOD allows exactly one per process.
FMOD::System gSystem;
FMOD::Sound gSounds[kMaxSounds];
FMOD::DSP gDsps[kMaxDsps];
FMOD_DSP_DESCRIPTION gDspDescriptionCopy[kMaxDsps]{};
bool gDspHasDescription[kMaxDsps]{};
FMOD::DSPConnection gConnections[kMaxConnections];
FMOD::ChannelGroup gGroups[kMaxChannelGroups];
FMOD::Channel gChannels[kMaxChannels];
uint32_t gChannelQueuedCallbacks[kMaxChannels]{};

// Compact active-voice index (inspired by tlou-nx changed_voices / quiet_effects):
// keeps render() and fmodSystemUpdate() O(active) instead of scanning all 1024
// slots, and caches effective channel*group gain with an epoch counter so
// multi-car scenes avoid repeated ChannelGroup parent-chain walks.
uint16_t gActiveVoiceIdx[kMaxChannels]{};
uint16_t gChannelActivePosPlus1[kMaxChannels]{}; // 0 = inactive, else (pos + 1)
uint32_t gActiveVoiceCount = 0;
uint32_t gGroupGainEpoch = 1;
float gChannelCachedGain[kMaxChannels]{};
uint32_t gChannelGainEpoch[kMaxChannels]{};
uint64_t gQuietVoiceBlocksSkipped = 0;

std::ptrdiff_t dspPoolIndex(const FMOD::DSP* dsp) {
    if (dsp >= gDsps && dsp < gDsps + kMaxDsps) {
        return dsp - gDsps;
    }
    return -1;
}

std::ptrdiff_t channelPoolIndex(const FMOD::Channel* ch) {
    if (ch >= gChannels && ch < gChannels + kMaxChannels) {
        return ch - gChannels;
    }
    return -1;
}

inline void bumpGroupGainEpoch() {
    ++gGroupGainEpoch;
    if (gGroupGainEpoch == 0u) gGroupGainEpoch = 1u;
}

inline void markChannelGainDirty(const FMOD::Channel* ch) {
    const std::ptrdiff_t idx = channelPoolIndex(ch);
    if (idx >= 0) {
        gChannelGainEpoch[idx] = 0u;
    }
}

inline void activateChannel(FMOD::Channel* ch) {
    if (ch == nullptr) return;
    ch->active = true;
    const std::ptrdiff_t idx = channelPoolIndex(ch);
    if (idx < 0) return;
    gChannelGainEpoch[idx] = 0u;
    if (gChannelActivePosPlus1[idx] == 0u && gActiveVoiceCount < kMaxChannels) {
        const uint16_t pos = static_cast<uint16_t>(gActiveVoiceCount++);
        gActiveVoiceIdx[pos] = static_cast<uint16_t>(idx);
        gChannelActivePosPlus1[idx] = static_cast<uint16_t>(pos + 1u);
    }
}

inline void deactivateChannel(FMOD::Channel* ch) {
    if (ch == nullptr) return;
    ch->active = false;
    const std::ptrdiff_t idx = channelPoolIndex(ch);
    if (idx < 0) return;
    const uint16_t posPlus1 = gChannelActivePosPlus1[idx];
    if (posPlus1 == 0u) return;
    const uint32_t pos = static_cast<uint32_t>(posPlus1 - 1u);
    const uint32_t last = --gActiveVoiceCount;
    if (pos != last) {
        const uint16_t movedIdx = gActiveVoiceIdx[last];
        gActiveVoiceIdx[pos] = movedIdx;
        gChannelActivePosPlus1[movedIdx] = static_cast<uint16_t>(pos + 1u);
    }
    gChannelActivePosPlus1[idx] = 0u;
}

unsigned int gSoundCursor = 0;
unsigned int gDspCursor = 0;
unsigned int gGroupCursor = 0;
unsigned int gConnectionCursor = 0;
unsigned int gChannelCursor = 0;

// THE POOLS' FREE MARKERS.  A slot is free when it has been released -- and
// a NEVER-USED slot is free too.
//
// MEASURED 2026-11-16 (round racecount3): the shim's own self-test logged
// "bits=0xf1f expected=0xfff", and the three missing bits are exactly
// createSound (5), the callback that needs a channel (6) and playSound (7).
// The cause: the Sound and DSP pools searched for a slot with
// released==true, and every slot starts released==false -- so in a fresh
// session createSound() and createDSPByType() could not allocate ANYTHING.
// The guest could never make a sound and never make a DSP, and the game's
// audio code paths all failed on that.
//
// The ChannelGroup pool already had it right (owner==nullptr means free),
// which is why ITS bit passed.
//
// The marker is set once, before the first allocation, so the pools' meaning
// does not change: released==true still means "free", and the guest never
// sees the flag.
void markPoolsFree() {
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    for (unsigned int index = 0; index < kMaxSounds; ++index) {
        gSounds[index].released = true;
        gSounds[index].inUse = false;
    }
    for (unsigned int index = 0; index < kMaxDsps; ++index) {
        gDsps[index].released = true;
        gDsps[index].userData = nullptr;
        gDsps[index].owner = nullptr;
        gDsps[index].description = nullptr;
        gDspHasDescription[index] = false;
        gDspDescriptionCopy[index] = {};
    }
}

// ---- deferred callback queue ----------------------------------------------
//
// Answering a channel callback inline re-enters the engine from inside its own
// mixer pass (the reference port warns about exactly this in
// cloudcell_defer.h:13-20). Callbacks are therefore only ever *queued* from
// the thread that drives update(), and drained after the state pass has
// settled. gDraining stops a callback that calls update() again from
// recursing into the drain.
struct PendingCallback {
    FMOD::Channel* channel;
    FMOD_CHANNEL_CALLBACKTYPE type;
    uint64_t serial;
};
PendingCallback gQueue[kMaxQueue];
unsigned int gQueueHead = 0;
unsigned int gQueueTail = 0;
unsigned int gQueueDropped = 0;
bool gDraining = false;

bool gSelfTestDone = false;
unsigned int gLoggedUpdates = 0;

constexpr const char* kGuestLogPath = "sdmc:/switch/rr3-native-rehost.guest-view.log";

// DspNode lives in namespace FMOD; the helpers below work on the list itself.
using FMOD::DspNode;

void logLine(const char* phase, const char* details) {
    rr3::appendGuestBootLine(kGuestLogPath, phase, 900, 0, details);
}

void formatCounters(char* out, size_t capacity) {
    const rr3::FmodShimStats& s = gStats;
    std::snprintf(out, capacity,
                  "inits=%u updates=%u sounds=%u streams=%u dsps=%u groups=%u addDSP=%u "
                  "appends=%u unlinks=%u chan=%u cqueued=%u cdelivered=%u cdone=%u "
                  "rel=%u selftest=0x%llx dropped=%u audible=%u",
                  s.systemInits, s.systemUpdates, s.soundCreates, s.streamCreates,
                  s.dspCreates, s.channelGroupCreates, s.addDspCalls, s.listAppends,
                  s.listUnlinks, s.channelsStarted, s.callbacksQueued,
                  s.callbacksDelivered, s.callbackDoneDelivered, s.dspReleased,
                  static_cast<unsigned long long>(s.selfTestBits), gQueueDropped,
                  s.audible);
}

void enqueueCallback(FMOD::Channel* channel, FMOD_CHANNEL_CALLBACKTYPE type) {
    if (channel == nullptr || channel->callback == nullptr) {
        return;
    }
    const unsigned int next = (gQueueTail + 1U) % kMaxQueue;
    if (next == gQueueHead) {
        // Bounded queue: drop rather than grow, and count it so the log shows
        // it if it ever happens.
        ++gQueueDropped;
        return;
    }
    gQueue[gQueueTail].channel = channel;
    gQueue[gQueueTail].type = type;
    gQueue[gQueueTail].serial = channel->serial;
    gQueueTail = next;
    const std::ptrdiff_t chIdx = channelPoolIndex(channel);
    if (chIdx >= 0) {
        ++gChannelQueuedCallbacks[chIdx];
    }
    ++gStats.callbacksQueued;
}

// Drained after the update() state pass, never inside it.
void drainCallbackQueue() {
    if (gDraining) {
        return;
    }
    gDraining = true;
    while (gQueueHead != gQueueTail) {
        const PendingCallback entry = gQueue[gQueueHead];
        gQueueHead = (gQueueHead + 1U) % kMaxQueue;
        FMOD::Channel* channel = entry.channel;
        const std::ptrdiff_t chIdx = channelPoolIndex(channel);
        if (chIdx >= 0 && gChannelQueuedCallbacks[chIdx] > 0U) {
            --gChannelQueuedCallbacks[chIdx];
        }
        if (channel == nullptr || channel->callback == nullptr) {
            continue;
        }
        if (channel->serial != entry.serial) continue;
        // The guest calls Channel::getUserData on x0 at 0xc081a4.
        channel->delivering = true;
        auto callback=channel->callback;
        { OutsideStateLock unlock; callback(reinterpret_cast<FMOD_CHANNEL*>(channel), entry.type, nullptr, nullptr); }
        channel->delivering = false;
        ++gStats.callbacksDelivered;
    }
    gDraining = false;
}

// 0xc075ec: mode 0x490, x1=NULL, exinfo+0x38 is the read callback.
// 0xc075fc installs userdata afterwards. 0xc001f0 takes Sound* directly;
// 0xc00204 passes (userdata, destination, byte count) to the PCM producer.
constexpr uint32_t kOpenUser=0x400, kMemory=0x800, kMemoryPoint=0x10000000;
constexpr uint32_t kClipLimit=16*1024*1024, kClipPool=64*1024*1024;
uint32_t gClipBytes=0;
uint64_t gSerial=0;

inline bool hasSampleSource(const FMOD::Sound& s) {
    return s.clip.data != nullptr || s.mp3Stream != nullptr;
}
uintptr_t readerThread() {
#ifdef __SWITCH__
    return threadGetCurHandle();
#else
    static thread_local int identity;
    return reinterpret_cast<uintptr_t>(&identity);
#endif
}
// Prevent a second read while a control thread retires the guest-owned
// userdata. The callback itself may clear/release its sound without waiting
// for itself. Pool reuse is forbidden until all readers AND retirees leave.
struct RetireRead {
    FMOD::Sound& s;
    explicit RetireRead(FMOD::Sound& sound):s(sound) {
        ++s.retirePins;
        // Bound the wait to 250 ms so race-exit teardown can never permanently
        // deadlock on an AB-BA lock inversion with a guest read callback.
        unsigned int waitedMs = 0;
        while (s.readPins && s.readOwner!=readerThread() && waitedMs < 250U) {
            OutsideStateLock unlock;
#ifdef __SWITCH__
            svcSleepThread(1000000);
#else
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
            ++waitedMs;
        }
        if (s.readPins && s.readOwner!=readerThread()) {
            char warn[160];
            std::snprintf(warn, sizeof(warn),
                          "sound=%.63s readPins=%u waited_ms=%u",
                          s.name, s.readPins, waitedMs);
            logLine("phase=fmod-retire-timeout", warn);
        }
    }
    ~RetireRead() { --s.retirePins; }
};
bool gMixing=false;
int64_t gLastUs=0;
uint32_t gFraction=0;

enum class Source { user, wav, mp3, openFail, bounds, invalidUser, invalidWav, invalidMp3, unknown, count };
const char* const sourceNames[]={"openuser","wav","mp3","open-failed","invalid-range","unsupported-openuser","invalid-wav-or-budget","invalid-mp3-or-budget","unknown-format"};
void traceSource(Source kind, const char* path, const FMOD::Sound& s, uint32_t offset, uint32_t length) {
    // Keep distinct failure classes visible even when many files fail alike.
    static unsigned perClass[unsigned(Source::count)]{}, lines=0;
    static uint32_t seen[31]{};
    if (lines>=32) return;
    uint32_t key=(2166136261u^unsigned(kind))*16777619u^s.mode;
    for(const char* p=path; *p; ++p) key=(key^uint8_t(*p))*16777619u;
    for(unsigned i=0;i<lines;++i) if(seen[i]==key) return;
    if(lines==31) { logLine("phase=fmod-source","budget exhausted"); ++lines; return; }
    if(perClass[unsigned(kind)]>=5) return;
    seen[lines++]=key; ++perClass[unsigned(kind)];
    char msg[480];
    std::snprintf(msg,sizeof(msg),"result=%s filename=%.280s mode=0x%x fileoffset=%u length=%u frames=%u rate=%u ch=%u",
        sourceNames[unsigned(kind)],path,s.mode,offset,length,s.sourceFrames,s.defaultFrequency,s.numChannels);
    for (char* p=msg;*p;++p) if (uint8_t(*p)<32) *p='?';
    logLine("phase=fmod-source",msg);
}

Source decodeSource(rr3::wave::Reader r, uint32_t budget, rr3::wave::Clip& clip,
                    Rr3Mp3Stream** outStream, uint32_t* outFrames,
                    uint32_t* outRate, uint32_t* outChannels) {
    uint8_t h[4]; if (!r.read(0,h,4)) return Source::bounds;
    if (!std::memcmp(h,"RIFF",4)) return rr3::wave::load(r,budget,clip)?Source::wav:Source::invalidWav;
    if (std::memcmp(h,"ID3",3) && !(h[0]==255 && (h[1]&0xe0)==0xe0)) return Source::unknown;
    if (r.size>RR3_MP3_MAX_STREAM_INPUT_BYTES || !budget || r.size>budget) return Source::bounds;
    auto* buf=r.memory?nullptr:static_cast<uint8_t*>(std::malloc(r.size));
    Rr3Mp3Stream* stream=nullptr;
    if (r.memory || (buf && r.read(0,buf,r.size))) {
        stream=rr3_mp3_stream_open(r.memory?r.memory:buf,r.size,outFrames,outRate,outChannels);
    }
    std::free(buf);
    if (!stream) return Source::invalidMp3;
    *outStream=stream;
    return Source::mp3;
}

void loadSource(FMOD::Sound& s, const char* data, const FMOD_CREATESOUNDEXINFO* info) {
    const uint32_t bytes=info && info->cbsize>=8?info->length:0;
    const uint32_t offset=info && info->cbsize>=12?info->fileoffset:0;
    const uint32_t availPool=kClipPool>gClipBytes?kClipPool-gClipBytes:0u;
    const uint32_t budget=std::min(kClipLimit,availPool);
    const char* path="<openuser>";
    Source result=Source::bounds;
    s.mp3=false;
    s.mp3Stream=nullptr;
    uint32_t streamFrames=0, streamRate=0, streamChannels=0;
    if (s.mode & kOpenUser) {
        if (s.pcmReadCallback && s.format==FMOD_SOUND_FORMAT_PCM16 &&
            s.numChannels>=1 && s.numChannels<=2 && s.defaultFrequency>=8000 &&
            s.defaultFrequency<=96000 && bytes%(2*s.numChannels)==0)
            s.sourceFrames=bytes/(2*s.numChannels);
        result=s.sourceFrames?Source::user:Source::invalidUser;
    } else if (s.mode & (kMemory|kMemoryPoint)) {
        path="<memory>";
        if (data && !offset && bytes>=4 && bytes<=kClipLimit+65536)
            result=decodeSource({reinterpret_cast<const uint8_t*>(data),nullptr,bytes},budget,s.clip,
                                &s.mp3Stream,&streamFrames,&streamRate,&streamChannels);
    } else if (data) {
        path=data;
        const char* leaf=std::strrchr(data,'/');
        std::snprintf(s.name,sizeof(s.name),"%.63s",leaf?leaf+1:data);
        if (auto* fp=rr3::guestFopen(data,"rb")) {
            if (!std::fseek(fp,0,SEEK_END)) {
                const long n=std::ftell(fp);
                if (n>=0 && offset<=uint64_t(n)) {
                    const auto avail=uint64_t(n)-offset;
                    const uint64_t size=bytes?bytes:avail;
                    if(size<=avail && size<=kClipLimit+65536)
                        result=decodeSource({nullptr,fp,uint32_t(size),offset},budget,s.clip,
                                            &s.mp3Stream,&streamFrames,&streamRate,&streamChannels);
                }
            }
            std::fclose(fp);
        } else result=Source::openFail;
    } else path="<null>";
    if (s.clip.data) {
        gClipBytes+=s.clip.bytes;
        if(result==Source::wav) ++gStats.wavLoads; else { s.mp3=true; ++gStats.mp3Loads; }
        s.sourceFrames=s.clip.frames; s.defaultFrequency=s.clip.rate; s.numChannels=s.clip.channels;
    } else if (s.mp3Stream) {
        gClipBytes+=static_cast<uint32_t>(rr3_mp3_stream_bytes(s.mp3Stream));
        s.mp3=true; ++gStats.mp3Loads;
        s.sourceFrames=streamFrames; s.defaultFrequency=streamRate; s.numChannels=streamChannels;
    }
    if (s.sourceFrames) s.lengthMs=uint32_t(uint64_t(s.sourceFrames)*1000/s.defaultFrequency);
    else ++gStats.sourceUnsupported;
    traceSource(result,path,s,offset,bytes);
}

// Read-only anomaly investigation. The per-(event,source) quotas reserve slots
// for late menu taps and music even if hundreds of procedural voices start first.
// Touch sdmc:/switch/rr3-native-rehost/fmod-voice-trace.off BEFORE launch to disable.
bool voiceTraceOn() {
    static const bool enabled=[] {
#ifdef __SWITCH__
        if (auto* f=std::fopen("sdmc:/switch/rr3-native-rehost/fmod-voice-trace.off","rb")) {
            std::fclose(f); return false;
        }
#endif
        return true;
    }();
    return enabled;
}
float groupGain(const FMOD::ChannelGroup* group) {
    float gain=1.f;
    for (unsigned depth=0;group && depth<kMaxChannelGroups;++depth,group=group->parent)
        gain*=group->volume;
    return gain;
}
float effectiveGain(const FMOD::Channel& c) {
    const float v=c.volume*groupGain(c.group);
    return std::isfinite(v)?std::clamp(v,-4.f,4.f):0.f;
}
inline float cachedEffectiveGain(const FMOD::Channel& c) {
    const std::ptrdiff_t idx = channelPoolIndex(&c);
    if (idx >= 0) {
        if (gChannelGainEpoch[idx] == gGroupGainEpoch) {
            return gChannelCachedGain[idx];
        }
        const float g = effectiveGain(c);
        gChannelCachedGain[idx] = g;
        gChannelGainEpoch[idx] = gGroupGainEpoch;
        return g;
    }
    return effectiveGain(c);
}
enum class VoiceEvent { play, pause, resume, route, volumeZero, volumeOn, read, preNZ, postNZ, stop, end, release, count };
// Each accepted event owns one immutable slot for the session. This uses the
// existing quota, so a stalled log cannot allocate, overwrite, or block producers.
constexpr unsigned kVoiceKinds=6, kVoiceQuota=2;
char gVoiceLog[kVoiceKinds*unsigned(VoiceEvent::count)*kVoiceQuota][520];
unsigned gVoiceProduced=0, gVoiceClaimed=0; // protected by stateMutex
// Setters run on guest threads. Record under the pool lock; never call the log sink here.
constexpr unsigned kGroupLogLimit=kMaxChannelGroups*2;
char gGroupLog[kGroupLogLimit][320];
unsigned gGroupProduced=0, gGroupClaimed=0;
void groupChain(const FMOD::ChannelGroup* g,char* dst,size_t cap) {
    size_t pos=0; dst[0]=0;
    for(unsigned depth=0;g && depth<kMaxChannelGroups;g=g->parent,++depth) {
        const int n=std::snprintf(dst+pos,cap-pos,"%s%.31s:%.6g",depth?">":"",g->name,double(g->volume));
        if(n<0 || size_t(n)>=cap-pos) { std::memcpy(dst+cap-4,"...",4); return; }
        pos+=size_t(n);
    }
}
void traceGroupEdge(FMOD::ChannelGroup& g,float before,uintptr_t caller) {
    if ((before==0.f)==(g.volume==0.f) || g.owner!=&gSystem || !voiceTraceOn()) return;
    const unsigned bit=g.volume==0.f?1:2;
    if(bit==1) g.traceZeroCaller=caller;
    if((g.traceVolumeEdges&bit) || gGroupProduced>=kGroupLogLimit) return;
    g.traceVolumeEdges|=bit;
    char chain[168]; groupChain(&g,chain,sizeof(chain));
    auto& msg=gGroupLog[gGroupProduced++];
    std::snprintf(msg,sizeof(msg),"op=setVolume caller=0x%llx from=%.6g to=%.6g chain=%s",
        (unsigned long long)caller,double(before),double(g.volume),chain);
}
void traceVoice(FMOD::Channel& c,VoiceEvent event) {
    if (!voiceTraceOn() || !c.sound || c.sound->owner!=&gSystem) return;
    const unsigned e=unsigned(event), bit=1u<<e;
    if(c.traceEvents&bit) return;
    c.traceEvents|=bit;
    const auto& s=*c.sound;
    const unsigned kind=s.mode&kOpenUser?0:!hasSampleSource(s)?5:s.mp3?1:(s.mode&(kMemory|kMemoryPoint))?2:
                        std::strstr(s.name,"interface_tap")?3:4;
    static uint8_t counts[kVoiceKinds][unsigned(VoiceEvent::count)]{};
    if(counts[kind][e]>=kVoiceQuota) return;
    ++counts[kind][e]; // at most 144 lines for the entire session; no per-frame spam
    const char* const kinds[]={"openuser","mp3","memwav","tap","wav","unsupported"};
    const char* const events[]={"play","pause","resume","route","vol-zero","vol-on","read","pre-nz","post-nz","stop","end","release"};
    auto& msg=gVoiceLog[gVoiceProduced++];
    std::snprintf(msg,sizeof(msg),"id=%llu type=%s event=%s file=%.62s index=%d paused=%d channel=%.6g group=%.31s groupGain=%.6g gain=%.6g pre=%u post=%u readBytes=%u rendered=%llu posMs=%u srcFrames=%u rate=%u freq=%.0f",
        (unsigned long long)c.serial,kinds[kind],events[e],s.name,c.requestedIndex,int(c.paused),double(c.volume),
        c.group?c.group->name:"<none>",double(groupGain(c.group)),double(effectiveGain(c)),c.tracePre,c.tracePost,
        c.traceReadBytes,(unsigned long long)c.traceRendered,c.positionMs,s.sourceFrames,s.defaultFrequency,double(c.frequency));
    if(c.group && (event==VoiceEvent::route || event==VoiceEvent::preNZ)) {
        char chain[168]; groupChain(c.group,chain,sizeof(chain));
        const auto* zero=c.group;
        for(unsigned d=0;zero && zero->volume!=0.f && d<kMaxChannelGroups;++d) zero=zero->parent;
        const size_t at=std::strlen(msg);
        std::snprintf(msg+at,sizeof(msg)-at," zero=%.31s zeroCaller=0x%llx chain=%s",
            zero?zero->name:"<none>",(unsigned long long)(zero?zero->traceZeroCaller:0),chain);
    }
    // The frame owner writes the snapshot after releasing the state lock.
}

void finishVoice(FMOD::Channel& c) {
    traceVoice(c,VoiceEvent::end);
    deactivateChannel(&c); c.finished=true; c.callbackPhase=2;
    enqueueCallback(&c,FMOD_CHANNEL_CALLBACK_END);
    enqueueCallback(&c,FMOD_CHANNEL_CALLBACK_DONE);
    ++gStats.callbackDoneDelivered;
}

// quiet_effects O(1) fast-forward for sample-backed (WAV/MP3) voices whose
// effective gain is 0: skips all sample lookups, MP3 decoding, and mixing while
// preserving exact phase, loop wrap, completion callback, and positionMs.
uint32_t fastForwardSilentVoice(FMOD::Channel& c, const FMOD::Sound& s,
                                uint32_t frames, uint32_t rate, uint64_t limit) {
    uint32_t remFrames = frames;
    uint32_t stepped = 0;
    while (remFrames > 0u && c.active) {
        if ((c.mode & 2u) && c.loopCount != 0) {
            const uint64_t first = uint64_t(c.loopFirst) * 48000ull;
            const uint64_t end = (uint64_t(c.loopLast) + 1ull) * 48000ull;
            const uint64_t span = (end > first) ? (end - first) : 48000ull;
            if (c.loopCount < 0 && end <= limit) {
                // Infinite loop within [first, end): advance all remaining frames in O(1).
                c.phase += uint64_t(remFrames) * rate;
                if (c.phase >= end) {
                    const uint64_t wraps = 1ull + (c.phase - end) / span;
                    c.phase -= wraps * span;
                    c.cacheAt = uint32_t(c.phase / 48000ull);
                    c.cacheCount = 0;
                }
                stepped += remFrames;
                remFrames = 0;
                if (c.phase >= limit) {
                    c.phase = limit;
                    c.positionMs = c.lengthMs;
                    finishVoice(c);
                }
                break;
            }
            // Finite loop: step cleanly until either loop wraps or remaining frames finish.
            if (c.phase < end) {
                const uint64_t toEnd = end - c.phase;
                const uint64_t stepsToWrap = (toEnd + rate - 1ull) / rate;
                if (stepsToWrap > remFrames) {
                    c.phase += uint64_t(remFrames) * rate;
                    stepped += remFrames;
                    remFrames = 0;
                    if (c.phase >= limit) {
                        c.phase = limit;
                        c.positionMs = c.lengthMs;
                        finishVoice(c);
                    }
                    break;
                }
                c.phase += stepsToWrap * rate;
                stepped += uint32_t(stepsToWrap);
                remFrames -= uint32_t(stepsToWrap);
                uint64_t wraps = 1ull + (c.phase - end) / span;
                if (c.loopCount > 0) {
                    wraps = std::min(wraps, uint64_t(c.loopCount));
                    c.loopCount -= int(wraps);
                }
                c.phase -= wraps * span;
                c.cacheAt = uint32_t(c.phase / 48000ull);
                c.cacheCount = 0;
                if (c.phase >= limit) {
                    c.phase = limit;
                    c.positionMs = c.lengthMs;
                    finishVoice(c);
                }
                continue;
            }
        }
        // Non-looping (or past loop region): advance directly to limit or remFrames.
        const uint64_t toLimit = (limit > c.phase) ? (limit - c.phase) : 1ull;
        const uint64_t stepsToEnd = (toLimit + rate - 1ull) / rate;
        if (stepsToEnd <= remFrames) {
            stepped += uint32_t(stepsToEnd);
            c.phase = limit;
            c.positionMs = c.lengthMs;
            finishVoice(c);
            break;
        }
        c.phase += uint64_t(remFrames) * rate;
        stepped += remFrames;
        remFrames = 0;
    }
    if (c.active) {
        c.positionMs = uint32_t(c.phase / (48ull * s.defaultFrequency));
    }
    ++gQuietVoiceBlocksSkipped;
    return stepped;
}

// All scratch belongs to the caller thread. No callback is ever invoked from
// the audio device. Stop/release/reuse during a read invalidates its result.
uint32_t render(FMOD::System* sys, uint32_t frames, int16_t* out) {
    constexpr uint32_t block=256;
    static int64_t mix[block*2];
    const uint32_t snapCount = gActiveVoiceCount;
    if (snapCount == 0u) return 0u;
    uint16_t activeSnap[kMaxChannels];
    std::memcpy(activeSnap, gActiveVoiceIdx, snapCount * sizeof(uint16_t));
    std::fill_n(mix, frames * 2u, int64_t(0));
    uint32_t used=0;
    const uint64_t newest=gSerial;
    const bool observe=voiceTraceOn();
    for (uint32_t vi = 0; vi < snapCount; ++vi) {
        auto& c = gChannels[activeSnap[vi]];
        auto* s=c.sound;
        if (!c.active || c.paused || c.serial>newest || !s || s->released || s->owner!=sys || !s->sourceFrames) continue;
        const bool sampleBacked = hasSampleSource(*s);
        if (!sampleBacked && (!s->userData || s->retirePins)) continue;
        const auto serial=c.serial;
        float gain=cachedEffectiveGain(c);
        int32_t gainQ15 = static_cast<int32_t>(std::lrintf(gain * 32768.0f));
        const unsigned rate=uint32_t(std::clamp(c.frequency,8000.f,96000.f));
        const uint64_t limit=uint64_t(s->sourceFrames)*48000ull;

        // quiet_effects fast-path: skip decoding/resampling/mixing when gain is 0
        // and voice-trace either is disabled or already observed pre-gain PCM.
        if (sampleBacked && gainQ15 == 0 && (!observe || c.tracePre != 0u)) {
            const uint32_t stepped = fastForwardSilentVoice(c, *s, frames, rate, limit);
            if (observe) {
                c.traceRendered += stepped;
            }
            used = std::max(used, stepped);
            if (observe && c.serial == serial && c.traceRendered) {
                traceVoice(c, VoiceEvent::read);
                if (c.tracePre) traceVoice(c, VoiceEvent::preNZ);
                if (c.tracePost) traceVoice(c, VoiceEvent::postNZ);
            }
            continue;
        }

        // Eliminate 2x 64-bit hardware divisions per sample in the inner mix loop:
        // track (srcIdx, phaseRem) incrementally and update positionMs once per block.
        uint32_t srcIdx = uint32_t(c.phase / 48000ull);
        uint32_t phaseRem = uint32_t(c.phase - uint64_t(srcIdx) * 48000ull);
        const uint32_t rateStepIdx = rate / 48000u;
        const uint32_t rateStepRem = rate - rateStepIdx * 48000u;
        const bool canLoop = (c.mode & 2u) != 0u;
        const uint64_t loopFirstPhase = uint64_t(c.loopFirst) * 48000ull;
        const uint64_t loopEndPhase = (uint64_t(c.loopLast) + 1ull) * 48000ull;
        const uint64_t loopSpanPhase = (loopEndPhase > loopFirstPhase) ? (loopEndPhase - loopFirstPhase) : 48000ull;
        auto advance=[&]() {
            c.phase += rate;
            srcIdx += rateStepIdx;
            phaseRem += rateStepRem;
            if (phaseRem >= 48000u) {
                phaseRem -= 48000u;
                ++srcIdx;
            }
            if (canLoop && c.loopCount != 0 && c.phase >= loopEndPhase) {
                uint64_t wraps = 1ull + (c.phase - loopEndPhase) / loopSpanPhase;
                if (c.loopCount > 0) {
                    wraps = std::min(wraps, uint64_t(c.loopCount));
                    c.loopCount -= int(wraps);
                }
                c.phase -= wraps * loopSpanPhase;
                srcIdx = uint32_t(c.phase / 48000ull);
                phaseRem = uint32_t(c.phase - uint64_t(srcIdx) * 48000ull);
                c.cacheAt = srcIdx;
                c.cacheCount = 0;
            }
            if (c.phase >= limit) {
                c.phase = limit;
                c.positionMs = c.lengthMs;
                finishVoice(c);
            }
        };

        for (uint32_t j=0;j<frames && c.active;++j) {
            const auto idx = srcIdx;
            int l=0,r=0;
            if (s->clip.data) {
                l=rr3::wave::sample(s->clip,idx,0); r=rr3::wave::sample(s->clip,idx,1);
            } else if (s->mp3Stream) {
                int16_t sl=0, sr=0;
                rr3_mp3_stream_sample(s->mp3Stream,idx,&sl,&sr);
                l=sl; r=sr;
            } else {
                while (idx>=c.cacheAt+c.cacheCount) {
                    const uint32_t at=c.cacheAt+c.cacheCount;
                    const unsigned last=uint32_t((c.phase+uint64_t(frames-j-1)*rate)/48000ull);
                    const unsigned count=std::min({block,s->sourceFrames-at,last-at+1,
                        s->decodeBufferLength?s->decodeBufferLength:block});
                    // Keep positionMs fresh before exposing state to the guest callback.
                    c.positionMs = uint32_t(c.phase / (48ull * s->defaultFrequency));
                    // Use separate aligned scratch: the guest can stop this
                    // voice and recycle its pool slot from inside the read.
                    alignas(16) int16_t pcm[block*2]{};
                    const unsigned bytes=count*s->numChannels*2;
                    using Read=FMOD_RESULT(*)(FMOD::Sound*,void*,unsigned);
                    ++gStats.pcmReadCalls;
                    const auto cb=reinterpret_cast<Read>(s->pcmReadCallback);
                    const auto userdata=s->userData;
                    ++s->readPins; s->readOwner=readerThread();
                    FMOD_RESULT result;
                    { OutsideStateLock unlock; result=cb(s,pcm,bytes); }
                    --s->readPins; s->readOwner=0;
                    if (userdata!=s->userData || s->retirePins) break;
                    if (c.serial!=serial || !c.active || c.paused || s->released || !s->userData) break;
                    if (result!=FMOD_OK) { ++gStats.pcmReadErrors; finishVoice(c); break; }
                    c.traceReadBytes=bytes;
                    gain=cachedEffectiveGain(c);
                    gainQ15 = static_cast<int32_t>(std::lrintf(gain * 32768.0f));
                    std::memcpy(c.cache,pcm,bytes); c.cacheAt=at; c.cacheCount=count;
                }
                if (c.serial!=serial || !c.active || c.paused || s->released || !s->userData ||
                    s->retirePins || idx<c.cacheAt || idx-c.cacheAt>=c.cacheCount) break;
                const auto k=(idx-c.cacheAt)*s->numChannels;
                l=c.cache[k]; r=c.cache[k+(s->numChannels==2)];
            }
            const int pl = static_cast<int32_t>((static_cast<int64_t>(l) * gainQ15) / 32768);
            const int pr = static_cast<int32_t>((static_cast<int64_t>(r) * gainQ15) / 32768);
            mix[j*2]+=pl; mix[j*2+1]+=pr;
            if (observe) {
                ++c.traceRendered;
                c.tracePre=std::max(c.tracePre,unsigned(std::max(std::abs(l),std::abs(r))));
                c.tracePost=std::max(c.tracePost,unsigned(std::max(std::abs(pl),std::abs(pr))));
            }
            used=std::max(used,j+1);
            advance();
        }
        if (c.serial == serial && c.active) {
            c.positionMs = uint32_t(c.phase / (48ull * s->defaultFrequency));
        }
        if (observe && c.serial==serial && c.traceRendered) {
            traceVoice(c,VoiceEvent::read);
            if(c.tracePre) traceVoice(c,VoiceEvent::preNZ);
            if(c.tracePost) traceVoice(c,VoiceEvent::postNZ);
        }
    }
    if (used) {
        // Append this block to one device buffer for the entire frame.
        for (unsigned j=0;j<used;++j) {
            for (unsigned k=2*j;k<2*j+2;++k) out[k]=int16_t(std::clamp<int64_t>(mix[k],-32768,32767));
            if (out[2*j] || out[2*j+1]) ++gStats.mixNonzeroFrames;
        }
        gStats.mixedFrames+=used;
    }
    return used;
}

void pumpAt(FMOD::System* sys,int64_t now) {
    if (sys!=&gSystem || !sys->initialised || sys->released || gMixing || gDraining) return;

    if (!gLastUs) { gLastUs=now; return; }
    const int64_t elapsed=now-gLastUs;
    if (elapsed<2000) return;
    gLastUs=now;
    const uint32_t ticks=uint32_t(elapsed%1000)*48+gFraction;
    gFraction=ticks%1000;
    const uint64_t owed=uint64_t(elapsed/1000)*48+ticks/1000;
    // Device time is authoritative when the guest frame clock runs ahead.
    // Do not advance a source through frames that cannot enter the queue.
    uint32_t due=uint32_t(std::min<uint64_t>(std::min(8192u,rr3::fmodAudioOutputHeadroom()),owed));
    gStats.clockDroppedFrames+=owed-due;
    gMixing=true;
    static int16_t batch[4096*2]; // one frame-owner; the sink copies before returning
    while (due && sys->initialised) {
        uint32_t chunk=std::min(due,4096u); due-=chunk;
        uint32_t written=0;
        while (chunk && sys->initialised) {
            const unsigned n=std::min(chunk,256u); chunk-=n;
            written+=render(sys,n,batch+2*written);
        }
        if (written && sys->initialised) {
            // Mix subtle procedural stereo rain patter, gusting wind & delayed rolling thunder SFX!
            const int wEff = rr3::weatherEffectiveMode();
            if (wEff >= 3) {
                static uint32_t s_wRng = 0x9E3779B9u;
                static float s_lpRainL = 0.0f, s_lpRainR = 0.0f;
                static float s_lpWind = 0.0f, s_lpThunder = 0.0f;
                static unsigned int s_lastThunderSeq = 0u;
                static int s_thunderDelay = -1;
                static int s_thunderSamples = 0;
                static float s_gustPhase = 0.0f;
                const unsigned int curSeq = rr3::weatherThunderSeq();
                if (wEff == 5 && curSeq != s_lastThunderSeq) {
                    s_lastThunderSeq = curSeq;
                    s_thunderDelay = 14000 + int((curSeq * 7919u) % 24000u);  // ~0.3..0.8s after flash!
                }
                const float wInt = rr3::weatherEffectiveIntensity();
                for (uint32_t j = 0; j < written; ++j) {
                    auto nextNoise = [&]() -> float {
                        s_wRng = s_wRng * 1664525u + 1013904223u;
                        return (float(int32_t(s_wRng >> 8)) / 8388608.0f) - 1.0f;
                    };
                    const float nL = nextNoise();
                    const float nR = nextNoise();
                    int32_t addL = 0, addR = 0;
                    // Rain patter (filtered stereo noise)
                    if (wEff == 4 || wEff == 5) {
                        const float rGain = (wEff == 5 ? 1650.0f : 1050.0f) * wInt;
                        s_lpRainL = s_lpRainL * 0.72f + nL * 0.28f;
                        s_lpRainR = s_lpRainR * 0.72f + nR * 0.28f;
                        addL += int32_t((nL * 0.22f + s_lpRainL * 0.78f) * rGain);
                        addR += int32_t((nR * 0.22f + s_lpRainR * 0.78f) * rGain);
                    }
                    // Gusting wind howl (Windy & Thunderstorm)
                    if (wEff == 3 || wEff == 5) {
                        s_gustPhase += 0.000018f;
                        const float gMod = 0.55f + 0.45f * std::sin(s_gustPhase);
                        const float windGain = (wEff == 5 ? 1200.0f : 1450.0f) * gMod * wInt;
                        s_lpWind = s_lpWind * 0.985f + nL * 0.015f;
                        const int32_t ws = int32_t(s_lpWind * windGain * 4.5f);
                        addL += ws;
                        addR += int32_t(ws * 0.92f);
                    }
                    // Rolling low-frequency thunder boom
                    if (s_thunderDelay > 0) {
                        --s_thunderDelay;
                        if (s_thunderDelay == 0) s_thunderSamples = 48000 * 3;
                    }
                    if (s_thunderSamples > 0) {
                        const float env = float(s_thunderSamples) / float(48000 * 3);
                        const float rumble = env * env * (0.65f + 0.35f * std::sin(float(s_thunderSamples) * 0.0009f));
                        s_lpThunder = s_lpThunder * 0.992f + nR * 0.008f;
                        const int32_t ts = int32_t(s_lpThunder * rumble * 28000.0f);
                        addL += ts;
                        addR += ts;
                        --s_thunderSamples;
                    }
                    batch[2 * j]     = int16_t(std::clamp<int32_t>(batch[2 * j] + addL, -32768, 32767));
                    batch[2 * j + 1] = int16_t(std::clamp<int32_t>(batch[2 * j + 1] + addR, -32768, 32767));
                }
            }
            uint64_t bytes;
            { OutsideStateLock unlock; bytes=rr3::fmodAudioStubEnqueuePcmInterleaved(batch,written,2); }
            gStats.mixAcceptedBytes+=bytes;
        }
    }
    drainCallbackQueue(); gMixing=false;
}

// ---- list helpers ----------------------------------------------------------

// Links `node` immediately before `sentinel`, so the list stays a cycle.
DspNode* appendNode(DspNode* sentinel, DspNode* node, FMOD::DSP* dsp) {
    node->dsp = dsp;
    node->prev = sentinel->prev;
    node->next = sentinel;
    sentinel->prev->next = node;
    sentinel->prev = node;
    if (dsp != nullptr) {
        dsp->node = node;
    }
    ++gStats.listAppends;
    return node;
}

// Unlinks a node from whatever cycle it is in. `sentinel` is not needed: the
// node's own neighbours are enough, and a single-node cycle cannot exist here
// because the sentinel is never the node passed in.
void unlinkNode(DspNode* node) {
    if (node == nullptr || node->prev == nullptr || node->next == nullptr) {
        return;
    }
    node->prev->next = node->next;
    node->next->prev = node->prev;
    node->prev = nullptr;
    node->next = nullptr;
    ++gStats.listUnlinks;
}

// Walks a list exactly the way the engine would, with a hard bound. Returns
// the number of nodes visited. Used by the self-test to prove termination.
unsigned int walkCount(const DspNode* sentinel) {
    if (sentinel == nullptr || sentinel->next == nullptr) {
        return 0;
    }
    unsigned int visited = 0;
    const DspNode* cursor = sentinel->next;
    while (cursor != nullptr && cursor != sentinel) {
        ++visited;
        cursor = cursor->next;
        if (visited > kMaxDsps) {
            break; // would be a cycle defect; bounded anyway
        }
    }
    return visited;
}

void resetSentinel(DspNode* sentinel) {
    sentinel->prev = sentinel;
    sentinel->next = sentinel;
    sentinel->dsp = nullptr;
}

// Resets a System to its post-construction state. The list sentinel is
// self-linked first, before any other member, so there is no window in which a
// walk could observe a null head. Kept as a free function rather than a member
// so it does not add a symbol the guest does not import.
void resetSystemState(FMOD::System* system) {
    resetSentinel(&system->dspSentinel);
    system->dspCount = 0;
    system->initialised = false;
    system->released = false;
    system->maxChannels = 512;
    system->initFlags = 0;
    system->dspClock = 0;
    system->dspBufferLength = 1024;
    system->dspNumBuffers = 2;
    system->softwareRate = 48000;
    system->softwareFormat = FMOD_SOUND_FORMAT_PCM16;
    system->softwareChannels = 2;
    system->softwareResampler = FMOD_DSP_RESAMPLER_DEFAULT;
    system->speakerMode = FMOD_SPEAKERMODE_STEREO;
    system->num3DListeners = 1;
    system->listenerPos = FMOD_VECTOR{0.0F, 0.0F, 0.0F};
    system->listenerVel = FMOD_VECTOR{0.0F, 0.0F, 0.0F};
    system->listenerForward = FMOD_VECTOR{0.0F, 0.0F, 1.0F};
    system->listenerUp = FMOD_VECTOR{0.0F, 1.0F, 0.0F};
    if (system == &gSystem) {
        bumpGroupGainEpoch();
    }
}

FMOD::DSPConnection* nextConnection() {
    // Prefer an unlinked slot so reusing a connection never corrupts a live
    // circular DSP list.
    for (unsigned int attempt = 0; attempt < kMaxConnections; ++attempt) {
        const unsigned int slot = (gConnectionCursor + attempt) % kMaxConnections;
        FMOD::DSPConnection* candidate = &gConnections[slot];
        if (candidate->node.prev == nullptr && candidate->node.next == nullptr) {
            gConnectionCursor = (slot + 1U) % kMaxConnections;
            return candidate;
        }
    }
    // Pool exhausted: unlink the oldest slot cleanly before handing it out.
    FMOD::DSPConnection* connection = &gConnections[gConnectionCursor];
    gConnectionCursor = (gConnectionCursor + 1U) % kMaxConnections;
    if (connection->node.dsp != nullptr && connection->node.dsp->node == &connection->node) {
        connection->node.dsp->node = nullptr;
    }
    unlinkNode(&connection->node);
    connection->node.dsp = nullptr;
    connection->input = nullptr;
    connection->next = nullptr;
    return connection;
}

FMOD::DSP* allocDsp(FMOD_DSP_TYPE type, FMOD::System* owner) {
    // Prefer an unused slot so repeated graph builds do not exhaust the pool.
    for (unsigned int attempt = 0; attempt < kMaxDsps; ++attempt) {
        FMOD::DSP* candidate = &gDsps[(gDspCursor + attempt) % kMaxDsps];
        if (candidate->released) {
            gDspCursor = (gDspCursor + attempt + 1U) % kMaxDsps;
            candidate->released = false;
            candidate->userData = nullptr;
            candidate->description = nullptr;
            candidate->owner = owner;
            candidate->dspType = type;
            candidate->parameterIndex = -1;
            candidate->parameterValue = 0.0F;
            const std::ptrdiff_t idx = dspPoolIndex(candidate);
            if (idx >= 0) {
                gDspHasDescription[idx] = false;
                gDspDescriptionCopy[idx] = {};
            }
            ++gStats.dspCreates;
            return candidate;
        }
    }
    return nullptr;
}

FMOD::Channel* allocChannel(unsigned int index) {
    if (index < kMaxChannels && !gChannels[index].active &&
        !gChannels[index].delivering && gChannelQueuedCallbacks[index] == 0U) {
        FMOD::Channel* channel = &gChannels[index];
        std::memset(static_cast<void*>(channel), 0, sizeof(*channel));
        channel->dopplerLevel = 1.0F;
        channel->minDistance = 1.0F;
        channel->maxDistance = 20.0F;
        channel->frequency = 1.0F;
        channel->volume = 1.0F;
        markChannelGainDirty(channel);
        return channel;
    }
    for (unsigned int attempt = 0; attempt < kMaxChannels; ++attempt) {
        const unsigned int slot = (gChannelCursor + attempt) % kMaxChannels;
        if (!gChannels[slot].active && !gChannels[slot].delivering &&
            gChannelQueuedCallbacks[slot] == 0U) {
            gChannelCursor = (slot + 1U) % kMaxChannels;
            FMOD::Channel* channel = &gChannels[slot];
            std::memset(static_cast<void*>(channel), 0, sizeof(*channel));
            channel->dopplerLevel = 1.0F;
            channel->minDistance = 1.0F;
            channel->maxDistance = 20.0F;
            channel->frequency = 1.0F;
            channel->volume = 1.0F;
            markChannelGainDirty(channel);
            return channel;
        }
    }
    // Voice stealing fallback (matches FMOD Ex behavior): if every channel slot
    // is active (e.g., 43-car Daytona 500 or long multi-race sessions), steal
    // the oldest non-delivering voice (preferring voices with no queued callbacks
    // and paused/silent voices first) instead of returning nullptr and starving
    // playSound(). The caller assigns a fresh monotonic `serial` immediately,
    // invalidating any queued callback belonging to the stolen voice.
    FMOD::Channel* victim = nullptr;
    bool victimQuiet = false;
    bool victimUnqueued = false;
    for (unsigned int slot = 0; slot < kMaxChannels; ++slot) {
        FMOD::Channel* candidate = &gChannels[slot];
        if (candidate->delivering) {
            continue;
        }
        const bool unqueued = (gChannelQueuedCallbacks[slot] == 0U);
        const bool quiet = candidate->paused || (candidate->volume <= 0.0001F);
        if (victim == nullptr ||
            (unqueued && !victimUnqueued) ||
            (unqueued == victimUnqueued && quiet && !victimQuiet) ||
            (unqueued == victimUnqueued && quiet == victimQuiet &&
             candidate->serial < victim->serial)) {
            victim = candidate;
            victimQuiet = quiet;
            victimUnqueued = unqueued;
        }
    }
    if (victim != nullptr) {
        deactivateChannel(victim);
        std::memset(static_cast<void*>(victim), 0, sizeof(*victim));
        victim->dopplerLevel = 1.0F;
        victim->minDistance = 1.0F;
        victim->maxDistance = 20.0F;
        victim->frequency = 1.0F;
        victim->volume = 1.0F;
        markChannelGainDirty(victim);
        return victim;
    }
    return nullptr;
}

} // namespace

// ---------------------------------------------------------------------------
// System
// ---------------------------------------------------------------------------

namespace FMOD {

FMOD_RESULT fmodSystemInit(FMOD::System* self, int maxchannels, unsigned int flags, void* extradriverdata) {
    StateGuard lock(stateMutex);
    (void)extradriverdata;
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    resetSystemState(self);
    if (maxchannels > 0) {
        self->maxChannels = maxchannels;
    }
    self->initFlags = flags;
    self->initialised = true;
    self->released = false;
    ++gStats.systemInits;

    char details[128];
    std::snprintf(details, sizeof(details),
                  "backend=shim maxchannels=%d flags=0x%x buffer=%u numbuffers=%d "
                  "rate=%d format=%d output=opensl",
                  self->maxChannels, flags, self->dspBufferLength, self->dspNumBuffers, self->softwareRate,
                  static_cast<int>(self->softwareFormat));
    logLine("phase=fmod-shim-init", details);

    if (!gSelfTestDone) {
        gSelfTestDone = true;
        const uint64_t bits = rr3::fmodShimSelfTest();
        gStats.selfTestBits = static_cast<uint32_t>(bits);
        char selfTest[64];
        std::snprintf(selfTest, sizeof(selfTest), "bits=0x%llx expected=0xfff",
                      static_cast<unsigned long long>(bits));
        logLine("phase=fmod-shim-selftest", selfTest);
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemCreateSound(FMOD::System* self, const char* name, unsigned int mode, FMOD_CREATESOUNDEXINFO* exinfo, FMOD::Sound** sound) {
    StateGuard lock(stateMutex);
    if (sound != nullptr) {
        *sound = nullptr;
    }
    if (self == nullptr || sound == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    // THE POOL MUST HAVE A FREE SLOT.  See markPoolsFree().
    markPoolsFree();
    FMOD::Sound* created = nullptr;
    for (unsigned int attempt = 0; attempt < kMaxSounds; ++attempt) {
        FMOD::Sound* candidate = &gSounds[(gSoundCursor + attempt) % kMaxSounds];
        if (candidate->released && !candidate->readPins && !candidate->retirePins) {
            gSoundCursor = (gSoundCursor + attempt + 1U) % kMaxSounds;
            created = candidate;
            break;
        }
    }
    if (created == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    created->userData = nullptr;
    created->released = false;
    created->inUse = false;
    created->isStream = false;
    // READY immediately, deterministically -- AND READY IS 0 IN THE GUEST'S
    // GENERATION.  See the FMOD_OPENSTATE enum for the measurement.
    created->openState = FMOD_OPENSTATE_READY;
    created->lengthMs = 1000;
    // THE GUEST'S OWN exinfo FIELDS, AT THE GUEST'S OWN OFFSETS.
    //
    // MEASURED: libRealRacing3.so 0xc075ec fills a 216-byte
    // FMOD_CREATESOUNDEXINFO (numchannels +0x0c, defaultfrequency +0x10,
    // format +0x14, decodebufferlength +0x18, PCM callback +0x38).
    //
    // THE LENGTH IS NOT TAKEN AS MILLISECONDS.  FMOD's exinfo length is a
    // BYTE count and the port used to copy it straight into lengthMs.  That
    // was harmless while getLength answered 0 for every type the guest
    // uses; now that getLength answers the guest's real types, a byte count
    // would be PUBLISHED AS A MILLISECOND COUNT.  It is kept apart.
    created->owner = self;
    created->mode = mode;
    created->sourceFrames = 0;
    created->mp3Stream = nullptr;
    created->name[0] = 0;
    created->reportedCbsize = 0;
    created->numChannels = 0;
    created->defaultFrequency = 0;
    created->format = 0;
    created->decodeBufferLength = 0;
    created->pcmReadCallback = nullptr;
    if (exinfo != nullptr) {
        created->reportedCbsize = exinfo->cbsize;
        if (exinfo->cbsize >= 0x20U) {
            created->numChannels = exinfo->numchannels;
            created->defaultFrequency = exinfo->defaultfrequency;
            created->format = exinfo->format;
            created->decodeBufferLength = exinfo->decodebufferlength;
        }
        if (exinfo->cbsize >= 0x40U) {
            created->pcmReadCallback = exinfo->pcmreadcallback;
        }
    }
    if (self == &gSystem) loadSource(*created, name, exinfo);
    *sound = created;
    ++gStats.soundCreates;
    return FMOD_OK;
}

FMOD_RESULT fmodSystemCreateStream(FMOD::System* self, const char* name, unsigned int mode, FMOD_CREATESOUNDEXINFO* exinfo, FMOD::Sound** sound) {
    StateGuard lock(stateMutex);
    if (sound != nullptr) {
        *sound = nullptr;
    }
    if (self == nullptr || sound == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    const FMOD_RESULT result =
        fmodSystemCreateSound(self, name, mode, exinfo, sound);
    if (result == FMOD_OK && sound != nullptr && *sound != nullptr) {
        (*sound)->isStream = true;
        ++gStats.streamCreates;
        --gStats.soundCreates; // createSound already counted it
    }
    return result;
}

FMOD_RESULT fmodSystemCreateDSPByType(FMOD::System* self, FMOD_DSP_TYPE type, FMOD::DSP** dsp) {
    StateGuard lock(stateMutex);
    if (dsp != nullptr) {
        *dsp = nullptr;
    }
    if (self == nullptr || dsp == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    // THE POOL MUST HAVE A FREE SLOT.  See markPoolsFree().
    markPoolsFree();
    FMOD::DSP* created = allocDsp(type, self);
    if (created == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    *dsp = created;
    return FMOD_OK;
}

FMOD_RESULT fmodSystemCreateDSP(FMOD::System* self, FMOD_DSP_DESCRIPTION* description, FMOD::DSP** dsp) {
    StateGuard lock(stateMutex);
    if (dsp != nullptr) {
        *dsp = nullptr;
    }
    if (self == nullptr || dsp == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    // THE POOL MUST HAVE A FREE SLOT.  See markPoolsFree().
    markPoolsFree();
    const FMOD_DSP_TYPE type = FMOD_DSP_TYPE_UNKNOWN;
    FMOD::DSP* created = allocDsp(type, self);
    if (created == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (description != nullptr) {
        // Copy *description by value into inline pool storage so a stack-allocated
        // guest FMOD_DSP_DESCRIPTION cannot dangle after createDSP returns.
        created->description = description;
        const std::ptrdiff_t idx = dspPoolIndex(created);
        if (idx >= 0) {
            gDspDescriptionCopy[idx] = *description;
            gDspHasDescription[idx] = true;
            created->description = &gDspDescriptionCopy[idx];
        }
        char details[128];
        std::snprintf(details, sizeof(details),
                      "name=%.31s version=%u channels=%d read=%p",
                      created->description->name, created->description->version,
                      created->description->channels,
                      reinterpret_cast<void*>(created->description->read));
        logLine("phase=fmod-shim-createdsp", details);
    }
    *dsp = created;
    return FMOD_OK;
}


FMOD_RESULT fmodSystemCreateChannelGroup(FMOD::System* self, const char* name, FMOD::ChannelGroup** group) {
    StateGuard lock(stateMutex);
    (void)name;
    if (group != nullptr) {
        *group = nullptr;
    }
    if (self == nullptr || group == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    FMOD::ChannelGroup* created = nullptr;
    for (unsigned int attempt = 0; attempt < kMaxChannelGroups; ++attempt) {
        FMOD::ChannelGroup* candidate = &gGroups[(gGroupCursor + attempt) % kMaxChannelGroups];
        if (candidate->owner == nullptr) {
            gGroupCursor = (gGroupCursor + attempt + 1U) % kMaxChannelGroups;
            created = candidate;
            break;
        }
    }
    if (created == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    resetSentinel(&created->dspSentinel);
    resetSentinel(&created->groupSentinel);
    created->owner = self;
    created->volume = 1.0F;
    created->parent=nullptr;
    created->traceVolumeEdges=0; created->traceZeroCaller=0;
    std::snprintf(created->name,sizeof(created->name),"%.31s",name?name:"<unnamed>");
    created->dspCount = 0;
    *group = created;
    ++gStats.channelGroupCreates;
    return FMOD_OK;
}

FMOD_RESULT fmodSystemAddDSP(FMOD::System* self, FMOD::DSP* input, FMOD::DSPConnection** connection) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        if (connection != nullptr) *connection = nullptr;
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (self->dspSentinel.next == nullptr) {
        // Defensive: the sentinel can only be null before the first init, but
        // repairing it here costs one branch and makes the walk safe even then.
        resetSystemState(self);
    }
    ++gStats.addDspCalls;
    FMOD::DSPConnection* link = nextConnection();
    link->input = input;
    link->next = nullptr;
    if (input != nullptr) {
        input->owner = self;
        appendNode(&self->dspSentinel, &link->node, input);
        ++self->dspCount;
    }
    if (connection != nullptr) {
        *connection = link;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemGetDSPClock(FMOD::System* self, unsigned int* dspclock, unsigned int* dspclockprevious) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (dspclock != nullptr) {
        *dspclock = self->dspClock;
    }
    if (dspclockprevious != nullptr) {
        *dspclockprevious = self->dspClock;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemGetDSPBufferSize(FMOD::System* self, unsigned int* length, int* numbuffers) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (length != nullptr) {
        *length = self->dspBufferLength;
    }
    if (numbuffers != nullptr) {
        *numbuffers = self->dspNumBuffers;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemSetDSPBufferSize(FMOD::System* self, unsigned int length, int numbuffers) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (length != 0) {
        self->dspBufferLength = length;
    }
    if (numbuffers > 0) {
        self->dspNumBuffers = numbuffers;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemGetSoftwareFormat(FMOD::System* self, int* samplerate, FMOD_SOUND_FORMAT* format, int* numrawspeakers, int* numoutputchannels, FMOD_DSP_RESAMPLER* resampler, int* rawspeakers) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    // Every out-parameter is optional: the guest is allowed to pass null for
    // any of them, and dereferencing one would be a shim-side fault.
    if (samplerate != nullptr) {
        *samplerate = self->softwareRate;
    }
    if (format != nullptr) {
        *format = self->softwareFormat;
    }
    if (numrawspeakers != nullptr) {
        *numrawspeakers = self->softwareChannels;
    }
    if (numoutputchannels != nullptr) {
        *numoutputchannels = self->softwareChannels;
    }
    if (resampler != nullptr) {
        *resampler = self->softwareResampler;
    }
    if (rawspeakers != nullptr) {
        *rawspeakers = 0;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemSetSoftwareFormat(FMOD::System* self, int samplerate, FMOD_SOUND_FORMAT format, int numrawspeakers, int numoutputchannels, FMOD_DSP_RESAMPLER resampler) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    // A REQUEST IS NOT A CAPABILITY.  THE PORT HAS ONE DEVICE AND IT IS
    // 48000 / 2ch / PCM16.
    //
    // MEASURED: the guest reads the format back at 0xc090e0 and returns 0
    // ONLY IF the rate is 48000 (0xc090f4 `mov w10, #0xbb80`) AND the
    // format is 2 (0xc09100 `ccmp w8, #2`); otherwise it returns 25.
    // The old code copied the REQUEST into the state, so a request the port
    // could not honour would publish a format the guest then rejects.
    //
    // The request is kept for the log; the DEVICE's format is what the port
    // reports.
    self->requestedRate = samplerate;
    gStats.requestedRate = samplerate;
    (void)format;
    (void)numrawspeakers;
    (void)numoutputchannels;
    self->softwareResampler = resampler;
    return FMOD_OK;
}

FMOD_RESULT fmodSystemGetOutput(FMOD::System* self, FMOD_OUTPUTTYPE* output) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (output != nullptr) {
        *output = FMOD_OUTPUTTYPE_OPENSL;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemPlaySound(FMOD::System* self, FMOD_CHANNELINDEX channelindex, FMOD::Sound* sound, bool paused, FMOD::Channel** channel) {
    StateGuard lock(stateMutex);
    if (self == nullptr || sound == nullptr || sound->released || sound->owner != self) {
        if (channel != nullptr && channelindex != -2) {
            *channel = nullptr;
        }
        return FMOD_ERR_INVALID_HANDLE;
    }
    sound->inUse = true;
    FMOD::Channel* started = nullptr;
    if (static_cast<int>(channelindex) == -2 && channel != nullptr && *channel != nullptr) {
        // FMOD_CHANNEL_REUSE (-2): stop and reuse the caller's existing valid channel
        // slot instead of leaking it and allocating a fresh one.
        const std::ptrdiff_t reuseIdx = channelPoolIndex(*channel);
        if (reuseIdx >= 0 && !gChannels[reuseIdx].delivering) {
            FMOD::Channel* existing = &gChannels[reuseIdx];
            if (existing->active) {
                traceVoice(*existing, VoiceEvent::stop);
                deactivateChannel(existing);
                existing->finished = true;
            }
            std::memset(static_cast<void*>(existing), 0, sizeof(*existing));
            existing->dopplerLevel = 1.0F;
            existing->minDistance = 1.0F;
            existing->maxDistance = 20.0F;
            existing->frequency = 1.0F;
            existing->volume = 1.0F;
            markChannelGainDirty(existing);
            started = existing;
        }
    }
    if (started == nullptr) {
        const unsigned int wanted =
            (channelindex >= 0) ? static_cast<unsigned int>(channelindex) : 0xFFFFFFFFU;
        started = allocChannel(wanted);
    }
    if (started == nullptr) {
        if (channel != nullptr && channelindex != -2) {
            *channel = nullptr;
        }
        return FMOD_ERR_CHANNEL_STOLEN;
    }
    started->serial = ++gSerial;
    started->sound = sound;
    started->mode = sound->mode;
    started->loopCount = -1;
    started->loopLast = sound->sourceFrames?sound->sourceFrames-1:0;
    started->lengthMs = sound->lengthMs;
    started->positionMs = 0;
    started->paused = paused;
    started->finished = false;
    started->callbackPhase = 0;
    started->frequency = sound->defaultFrequency ? float(sound->defaultFrequency) : 48000.f;
    started->volume = 1.0F;
    activateChannel(started);
    if (channel != nullptr) {
        *channel = started;
    }
    started->requestedIndex=int(channelindex);
    traceVoice(*started,VoiceEvent::play);
    ++gStats.channelsStarted;
    return FMOD_OK;
}

FMOD_RESULT fmodSystemSetSpeakerMode(FMOD::System* self, FMOD_SPEAKERMODE mode) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->speakerMode = mode;
    return FMOD_OK;
}

FMOD_RESULT fmodSystemSet3DNumListeners(FMOD::System* self, int numlisteners) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (numlisteners >= 0) {
        self->num3DListeners = numlisteners;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemSet3DListenerAttributes(FMOD::System* self, int listener, const FMOD_VECTOR* pos, const FMOD_VECTOR* vel, const FMOD_VECTOR* forward, const FMOD_VECTOR* up) {
    StateGuard lock(stateMutex);
    (void)listener;
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (pos != nullptr) {
        self->listenerPos = *pos;
    }
    if (vel != nullptr) {
        self->listenerVel = *vel;
    }
    if (forward != nullptr) {
        self->listenerForward = *forward;
    }
    if (up != nullptr) {
        self->listenerUp = *up;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemGetVersion(FMOD::System* self, unsigned int* version) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (version != nullptr) {
        *version = kShimVersion;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemUpdate(FMOD::System* self) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    ++gStats.systemUpdates;
    if (gMixing || gDraining) return FMOD_OK;
    // The frame hook is the sole PCM producer; update only services logical state.
    if (self->dspSentinel.next == nullptr) {
        resetSystemState(self);
    }
    // The whole state pass first: nothing below is observable by a callback
    // until it is over.
    self->dspClock += self->dspBufferLength * static_cast<unsigned int>(self->dspNumBuffers > 0 ? self->dspNumBuffers : 1);

    const uint32_t snapCount = gActiveVoiceCount;
    if (snapCount > 0u) {
        uint16_t activeSnap[kMaxChannels];
        std::memcpy(activeSnap, gActiveVoiceIdx, snapCount * sizeof(uint16_t));
        for (uint32_t vi = 0; vi < snapCount; ++vi) {
            FMOD::Channel* channel = &gChannels[activeSnap[vi]];
            if (!channel->active || !channel->sound || channel->sound->owner != self ||
                channel->paused || channel->callback == nullptr) {
                continue;
            }
            if (channel->callbackPhase == 0) {
                // First update in which the game has installed a callback.
                channel->callbackPhase = 1;
                enqueueCallback(channel, FMOD_CHANNEL_CALLBACK_PLAYING);
                continue;
            }
            if (channel->callbackPhase == 1 && !channel->sound->sourceFrames) {
                // The sound is "finished". The guest's registered callback only
                // acts on type 0 (rr3+0xc08178 `cbz w1`), so END is the one that
                // matters; DONE is delivered alongside it for FMOD 5 semantics and
                // is a no-op for self guest. One-shot: never repeated.
                channel->callbackPhase = 2;
                deactivateChannel(channel);
                channel->finished = true;
                channel->positionMs = channel->lengthMs;
                enqueueCallback(channel, FMOD_CHANNEL_CALLBACK_END);
                enqueueCallback(channel, FMOD_CHANNEL_CALLBACK_DONE);
                ++gStats.callbackDoneDelivered;
            }
        }
    }

    // After the pass, not inside it (see the header note on re-entrancy).
    drainCallbackQueue();

    if (self == &gSystem && gLoggedUpdates < 6U) {
        ++gLoggedUpdates;
        if (gLoggedUpdates == 1U) {
            char details[128];
            std::snprintf(details, sizeof(details),
                          "dspNodes=%u walk=%u volume=0x%llx",
                          self->dspCount, walkCount(&self->dspSentinel),
                          static_cast<unsigned long long>(kShimVersion));
            logLine("phase=fmod-shim-update", details);
        }
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSystemRelease(FMOD::System* self) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    for (auto& sound:gSounds)
        if (sound.owner==self && !sound.released) fmodSoundRelease(&sound);
    for (auto& dsp:gDsps)
        if (dsp.owner==self && !dsp.released) fmodDSPRelease(&dsp);
    for (auto& group:gGroups) {
        if (group.owner == self) {
            DspNode* gcur = group.dspSentinel.next;
            while (gcur != nullptr && gcur != &group.dspSentinel) {
                DspNode* gnext = gcur->next;
                gcur->prev = nullptr;
                gcur->next = nullptr;
                gcur->dsp = nullptr;
                gcur = gnext;
            }
            resetSentinel(&group.dspSentinel);
            resetSentinel(&group.groupSentinel);
            group.owner = nullptr;
            group.parent = nullptr;
            group.dspCount = 0;
            group.childCount = 0;
        }
    }
    if (self==&gSystem) { gLastUs=0; gFraction=0; }
    bumpGroupGainEpoch();
    for (int i = static_cast<int>(gActiveVoiceCount) - 1; i >= 0; --i) {
        FMOD::Channel& ch = gChannels[gActiveVoiceIdx[i]];
        if (!ch.active || !ch.sound || ch.sound->owner == self) {
            deactivateChannel(&ch);
        }
    }
    // Tear the list down the same way it was built: unlink every node, then
    // re-arm the sentinel. A self->released System is still a valid object, because
    // the guest's finalizer holds the pointer.
    DspNode* cursor = self->dspSentinel.next;
    while (cursor != nullptr && cursor != &self->dspSentinel) {
        DspNode* next = cursor->next;
        cursor->prev = nullptr;
        cursor->next = nullptr;
        if (cursor->dsp != nullptr) {
            cursor->dsp->owner = nullptr;
        }
        cursor = next;
    }
    self->dspCount = 0;
    resetSentinel(&self->dspSentinel);
    self->released = true;
    self->initialised = false;
    return FMOD_OK;
}

// ---------------------------------------------------------------------------
// ChannelGroup
// ---------------------------------------------------------------------------

FMOD_RESULT fmodChannelGroupAddDSP(FMOD::ChannelGroup* self, FMOD::DSP* input, FMOD::DSPConnection** connection) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        if (connection != nullptr) *connection = nullptr;
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (self->dspSentinel.next == nullptr) {
        resetSentinel(&self->dspSentinel);
        resetSentinel(&self->groupSentinel);
    }
    ++gStats.addDspCalls;
    FMOD::DSPConnection* link = nextConnection();
    link->input = input;
    link->next = nullptr;
    if (input != nullptr) {
        input->owner = self->owner;
        appendNode(&self->dspSentinel, &link->node, input);
        ++self->dspCount;
    }
    if (connection != nullptr) {
        *connection = link;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodChannelGroupAddGroup(FMOD::ChannelGroup* self, FMOD::ChannelGroup* group) {
    StateGuard lock(stateMutex);
    if (self == nullptr || group == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (self->groupSentinel.next == nullptr) {
        resetSentinel(&self->dspSentinel);
        resetSentinel(&self->groupSentinel);
    }
    if (self->childCount >= 8U) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    for(auto* p=self;p;p=p->parent) if(p==group) return FMOD_ERR_INVALID_HANDLE;
    group->parent=self;
    group->owner = self->owner;
    appendNode(&self->groupSentinel, &self->childNodes[self->childCount], nullptr);
    ++self->childCount;
    bumpGroupGainEpoch();
    return FMOD_OK;
}

FMOD_RESULT fmodChannelGroupSetVolume(FMOD::ChannelGroup* self, float volume) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    const float before=self->volume;
    self->volume = volume;
    if (before != volume) {
        bumpGroupGainEpoch();
    }
    traceGroupEdge(*self,before,reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    return FMOD_OK;
}

// ---------------------------------------------------------------------------
// DSP
// ---------------------------------------------------------------------------

FMOD_RESULT fmodDSPSetParameter(FMOD::DSP* self, int index, float value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->parameterIndex = index;
    self->parameterValue = value;
    return FMOD_OK;
}

FMOD_RESULT fmodDSPGetUserData(FMOD::DSP* self, void** userdata) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        if (userdata != nullptr) *userdata = nullptr;
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (userdata == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    // THE GUEST'S read callback asks its own state for the user data:
    // state->instance->getUserData().  The guest never called
    // setUserData() on the DSP -- it put the object in the DESCRIPTION's
    // userdata field -- so the only honest answer is the description's.
    const std::ptrdiff_t idx = dspPoolIndex(self);
    if (idx >= 0 && gDspHasDescription[idx]) {
        *userdata = self->description != nullptr ? self->description->userdata
                                                 : gDspDescriptionCopy[idx].userdata;
    } else {
        *userdata = self->description != nullptr ? self->description->userdata
                                                 : self->userData;
    }
    return FMOD_OK;
}


FMOD_RESULT fmodDSPGetSystemObject(FMOD::DSP* self, FMOD::System** system) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        if (system != nullptr) *system = nullptr;
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (system == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    *system = self->owner;
    return FMOD_OK;
}

FMOD_RESULT fmodDSPRelease(FMOD::DSP* self) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    // Unlink from the owning graph so a self->released self->node never stays in a walk.
    if (self->node != nullptr) {
        unlinkNode(self->node);
        self->node = nullptr;
    }
    self->released = true;
    self->userData = nullptr;
    self->description = nullptr;
    self->owner = nullptr;
    const std::ptrdiff_t idx = dspPoolIndex(self);
    if (idx >= 0) {
        gDspHasDescription[idx] = false;
        gDspDescriptionCopy[idx] = {};
    }
    ++gStats.dspReleased;
    return FMOD_OK;
}

// ---------------------------------------------------------------------------
// Sound
// ---------------------------------------------------------------------------

FMOD_RESULT fmodSoundGetUserData(FMOD::Sound* self, void** userdata) {
    StateGuard lock(stateMutex);
    if (self == nullptr || userdata == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    *userdata = self->userData;
    return FMOD_OK;
}

FMOD_RESULT fmodSoundSetUserData(FMOD::Sound* self, void* userdata) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    RetireRead retire(*self);
    if (self->released) return FMOD_ERR_INVALID_HANDLE;
    self->userData = userdata;
    return FMOD_OK;
}

FMOD_RESULT fmodSoundGetOpenState(FMOD::Sound* self, FMOD_OPENSTATE* openstate, unsigned int* truezeroindex, bool* starterror, bool* stalledsound) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (openstate != nullptr) {
        *openstate = self->openState;
    }
    // THE GATE, COUNTED.  Every question the guest asks, and every question
    // that was answered READY -- and every one of those is a sound the
    // guest will actually start (libRealRacing3.so 0xc0568c).
    if (gCountOpenState) {
        ++gStats.openStateQueries;
        if (self->openState == FMOD_OPENSTATE_READY) {
            ++gStats.openStateReady;
        }
    }
    if (truezeroindex != nullptr) {
        *truezeroindex = self->lengthMs;
    }
    if (starterror != nullptr) {
        *starterror = false;
    }
    if (stalledsound != nullptr) {
        *stalledsound = false;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodSoundGetLength(FMOD::Sound* self, unsigned int* length, unsigned int lengthtype) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (length == nullptr) {
        return FMOD_OK;
    }
    // THE GUEST'S LENGTH TYPES ARE 1 AND 2, NEVER 0.
    //
    // MEASURED: libRealRacing3.so calls getLength with 1 (0xc07d48,
    // 0xc08aa0) and with 2 (0xc08730).  The port answered only 0, so the
    // guest ALWAYS GOT LENGTH 0 BACK.
    *length = (lengthtype == 2U && self->sourceFrames) ? self->sourceFrames :
              (lengthtype <= 2U) ? self->lengthMs : 0U;
    return FMOD_OK;
}

FMOD_RESULT fmodSoundRelease(FMOD::Sound* self) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    RetireRead retire(*self);
    for (auto& c:gChannels) if (c.sound==self) {
        if(c.active) traceVoice(c,VoiceEvent::release);
        deactivateChannel(&c); c.sound=nullptr; ++c.serial;
    }
    gClipBytes-=self->clip.bytes; std::free(self->clip.data); self->clip={};
    if (self->mp3Stream) {
        gClipBytes-=static_cast<uint32_t>(rr3_mp3_stream_bytes(self->mp3Stream));
        rr3_mp3_stream_close(self->mp3Stream);
        self->mp3Stream=nullptr;
    }
    self->sourceFrames=0; self->owner=nullptr;
    self->released = true;
    self->inUse = false;
    self->userData = nullptr;
    return FMOD_OK;
}

// ---------------------------------------------------------------------------
// Channel
// ---------------------------------------------------------------------------

FMOD_RESULT fmodChannelGetPosition(FMOD::Channel* self, unsigned int* position, unsigned int positiontype) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (position != nullptr) {
        // THE GUEST ASKS WITH 1, NEVER 0 (libRealRacing3.so 0xc07d38,
        // 0xc08ac8), so the old answer was always 0.
        *position = (positiontype <= 1U) ? self->positionMs :
                    positiontype==2U ? uint32_t(self->phase/48000) : 0U;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodChannelGetUserData(FMOD::Channel* self, void** userdata) {
    StateGuard lock(stateMutex);
    if (self == nullptr || userdata == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    *userdata = self->userData;
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetUserData(FMOD::Channel* self, void* userdata) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->userData = userdata;
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetCallback(
    FMOD::Channel* self, FMOD_RESULT (*callback)(FMOD_CHANNEL*, FMOD_CHANNEL_CALLBACKTYPE, void*,
                                                void*)) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    // Recorded only. The first delivery happens from System::update, never
    // from inside this call.
    self->callback = callback;
    self->callbackSet = callback != nullptr;
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetPosition(FMOD::Channel* self, unsigned int value, unsigned int positiontype) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (self->sound && hasSampleSource(*self->sound) && (positiontype==1 || positiontype==2)) {
        const auto& s=*self->sound;
        const uint64_t frame=positiontype==2 ? value : uint64_t(value)*s.defaultFrequency/1000;
        self->phase=std::min<uint64_t>(frame,s.sourceFrames-1)*48000;
        self->positionMs=uint32_t(self->phase/(48ull*s.defaultFrequency));
    } else if (!self->sound || !self->sound->sourceFrames) self->positionMs = value;
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetFrequency(FMOD::Channel* self, float value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (std::isfinite(value) && value>0.f) self->frequency = std::clamp(value,8000.f,96000.f);
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetLoopCount(FMOD::Channel* self, int value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->loopCount = value;
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetLoopPoints(FMOD::Channel* self, unsigned int loopstart, unsigned int loopend, unsigned int channels, unsigned int channelmode) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    // AAPCS w1=start, w2=start unit, w3=end, w4=end unit (RR3 0xc0875c..6c).
    const auto* sound=self->sound;
    if (!sound || !sound->sourceFrames) return FMOD_OK;
    auto frame=[&](unsigned pos,unsigned unit)->uint64_t {
        if (unit==2) return pos;
        if (unit==1) return uint64_t(pos)*sound->defaultFrequency/1000;
        return UINT64_MAX;
    };
    const auto first=frame(loopstart,loopend), last=frame(channels,channelmode);
    if(first>last || last>=sound->sourceFrames) return FMOD_ERR_INVALID_HANDLE;
    self->loopFirst=uint32_t(first); self->loopLast=uint32_t(last);
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSet3DAttributes(FMOD::Channel* self, const FMOD_VECTOR* pos, const FMOD_VECTOR* vel) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (pos != nullptr) {
        self->position = *pos;
    }
    if (vel != nullptr) {
        self->velocity = *vel;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetChannelGroup(FMOD::Channel* self, FMOD::ChannelGroup* value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->group = value;
    markChannelGainDirty(self);
    traceVoice(*self,VoiceEvent::route);
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSet3DDopplerLevel(FMOD::Channel* self, float value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->dopplerLevel = value;
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSet3DMinMaxDistance(FMOD::Channel* self, float min, float max) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->minDistance = min;
    self->maxDistance = max;
    return FMOD_OK;
}

FMOD_RESULT fmodChannelStop(FMOD::Channel* self) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (self->active) {
        // Real FMOD reports END when a channel is stopped; the guest's event
        // system needs that to release the self->sound.
        traceVoice(*self,VoiceEvent::stop);
        deactivateChannel(self);
        self->finished = true;
        enqueueCallback(self, FMOD_CHANNEL_CALLBACK_END);
        enqueueCallback(self, FMOD_CHANNEL_CALLBACK_DONE);
        ++gStats.callbackDoneDelivered;
        if (!gMixing) drainCallbackQueue();
    }
    return FMOD_OK;
}

FMOD_RESULT fmodChannelAddDSP(FMOD::Channel* self, FMOD::DSP* input, FMOD::DSPConnection** connection) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        if (connection != nullptr) *connection = nullptr;
        return FMOD_ERR_INVALID_HANDLE;
    }
    ++gStats.addDspCalls;
    FMOD::DSPConnection* link = nextConnection();
    link->input = input;
    link->next = nullptr;
    // Bounded array, not a linked list: a channel DSP chain is never walked by
    // the engine, so there is no walkable head to get wrong.
    if (input != nullptr && self->dspCount < 8U) {
        self->dsps[self->dspCount] = input;
        ++self->dspCount;
    }
    if (connection != nullptr) {
        *connection = link;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodChannelGetMode(FMOD::Channel* self, unsigned int* value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (value != nullptr) {
        *value = self->mode;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetMode(FMOD::Channel* self, unsigned int value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->mode = value;
    return FMOD_OK;
}

FMOD_RESULT fmodChannelGetPaused(FMOD::Channel* self, bool* value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    if (value != nullptr) {
        *value = self->paused;
    }
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetPaused(FMOD::Channel* self, bool value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->paused = value;
    traceVoice(*self,value?VoiceEvent::pause:VoiceEvent::resume);
    return FMOD_OK;
}

FMOD_RESULT fmodChannelSetVolume(FMOD::Channel* self, float value) {
    StateGuard lock(stateMutex);
    if (self == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    self->volume = value;
    markChannelGainDirty(self);
    traceVoice(*self,value==0.f?VoiceEvent::volumeZero:VoiceEvent::volumeOn);
    return FMOD_OK;
}

} // namespace FMOD

// ---------------------------------------------------------------------------
// The one C entry point. FMOD_System_Create must be extern "C": the guest
// imports the unmangled name.
// ---------------------------------------------------------------------------
extern "C" FMOD_RESULT FMOD_System_Create(FMOD::System** system) {
    (void)voiceTraceOn(); // probe the opt-out file before acquiring the pool lock
    StateGuard lock(stateMutex);
    if (system == nullptr) {
        return FMOD_ERR_INVALID_HANDLE;
    }
    resetSystemState(&gSystem);
    *system = &gSystem;
    ++gStats.systemCreates;
    // Logged unconditionally: this is the shim's first possible contact with the
    // guest, so its absence from the log is proof the guest never reached the
    // shim at all (as opposed to reaching it and not getting further).
    logLine("phase=fmod-shim-create", "FMOD_System_Create backend=shim");
    return FMOD_OK;
}

namespace rr3 {

void fmodShimPumpFrame() {
    std::unique_lock<StateMutex> lock(stateMutex,std::try_to_lock);
    if (!lock || gMixing || gDraining) return;
    ++gStats.framePumps;
    using namespace std::chrono;
    pumpAt(&gSystem,duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
    if (stateMutex.depth!=1 || (gVoiceClaimed==gVoiceProduced && gGroupClaimed==gGroupProduced)) return;
    const unsigned first=gVoiceClaimed, end=gVoiceClaimed=gVoiceProduced;
    const unsigned gf=gGroupClaimed, ge=gGroupClaimed=gGroupProduced;
    lock.unlock();
    for(unsigned i=gf;i<ge;++i) logLine("phase=fmod-group",gGroupLog[i]);
    for(unsigned i=first;i<end;++i) logLine("phase=fmod-voice",gVoiceLog[i]);
}

FmodShimStats fmodShimStats() {
    StateGuard lock(stateMutex);
    return gStats;
}

void fmodShimLogCounters(const char* reason) {
    StateGuard lock(stateMutex);
    char details[320];
    char counters[256];
    formatCounters(counters, sizeof(counters));
    std::snprintf(details, sizeof(details), "reason=%s %s", reason != nullptr ? reason : "(none)",
                  counters);
    logLine("phase=fmod-shim", details);
}

// Exercises exactly the defect class this shim exists to remove: a live
// object whose list head is 0. Uses local objects, so it cannot perturb the
// session's pools or counters.
uint64_t fmodShimSelfTest() {
    StateGuard lock(stateMutex);
    uint64_t passed = 0;
    const rr3::FmodShimStats before = gStats;

    FMOD::System probe;
    resetSystemState(&probe);
    if (fmodSystemInit(&probe, 32, 0, nullptr) != FMOD_OK) {
        return passed;
    }
    passed |= 1ULL << 0;

    if (probe.dspSentinel.next == &probe.dspSentinel &&
        probe.dspSentinel.prev == &probe.dspSentinel) {
        passed |= 1ULL << 1;
    }

    FMOD::DSP first;
    first.owner = &probe;
    FMOD::DSPConnection* link = nullptr;
    fmodSystemAddDSP(&probe, &first, &link);
    if (link != nullptr && walkCount(&probe.dspSentinel) == 1U) {
        passed |= 1ULL << 2;
    }

    FMOD::DSP second;
    second.owner = &probe;
    fmodSystemAddDSP(&probe, &second, nullptr);
    if (walkCount(&probe.dspSentinel) == 2U) {
        passed |= 1ULL << 3;
    }

    int sentinelToken = 0x5A5A;
    first.userData = &sentinelToken;
    void* readBack = nullptr;
    if (fmodDSPGetUserData(&first, &readBack) == FMOD_OK && readBack == &sentinelToken) {
        passed |= 1ULL << 4;
    }

        FMOD_CREATESOUNDEXINFO info{};
    info.cbsize = sizeof(info);
    info.length = 4321;
    FMOD::Sound* sound = nullptr;
    FMOD_OPENSTATE state = FMOD_OPENSTATE_LOADING;
    // THE PORT'S OWN SELF-TEST IS NOT A GUEST READ, so it must not be
    // counted as one.
    gCountOpenState = false;
    const FMOD_RESULT selfTestCreate =
        fmodSystemCreateSound(&probe, "self-test", 0, &info, &sound);
    const FMOD_RESULT selfTestState =
        (sound != nullptr)
            ? fmodSoundGetOpenState(sound, &state, nullptr, nullptr, nullptr)
            : FMOD_ERR_INVALID_HANDLE;
    gCountOpenState = true;
    if (selfTestCreate == FMOD_OK &&
        sound != nullptr &&
        selfTestState == FMOD_OK &&
        state == FMOD_OPENSTATE_READY) {
        passed |= 1ULL << 5;
    }

    // Callback delivery: END (0) is the only type the guest acts on.
    static int callbackHits = 0;
    static int lastType = -1;
    callbackHits = 0;
    lastType = -1;
    FMOD::Channel* probeChannel = nullptr;
    if (fmodSystemPlaySound(&probe, FMOD_CHANNEL_ALL, sound, false, &probeChannel) ==
            FMOD_OK &&
        probeChannel != nullptr) {
        passed |= 1ULL << 7;
    }
    if (probeChannel != nullptr) {
        fmodChannelSetCallback(
            probeChannel,
            [](FMOD_CHANNEL*, FMOD_CHANNEL_CALLBACKTYPE type, void*, void*) -> FMOD_RESULT {
                ++callbackHits;
                lastType = static_cast<int>(type);
                return FMOD_OK;
            });
        fmodSystemUpdate(&probe); // queues PLAYING
        fmodSystemUpdate(&probe); // queues END + DONE, then drains
        if (callbackHits >= 2 && lastType == static_cast<int>(FMOD_CHANNEL_CALLBACK_DONE)) {
            passed |= 1ULL << 6;
        }
    }

    FMOD::ChannelGroup* group = nullptr;
    if (fmodSystemCreateChannelGroup(&probe, "self-test", &group) == FMOD_OK &&
        group != nullptr) {
        FMOD::DSP third;
        third.owner = &probe;
        fmodChannelGroupAddDSP(group, &third, nullptr);
        if (group->dspSentinel.next != nullptr &&
            walkCount(&group->dspSentinel) == 1U) {
            passed |= 1ULL << 8;
        }
    }

    int channelToken = 0x1234;
    FMOD::Channel roundTrip;
    fmodChannelSetUserData(&roundTrip, &channelToken);
    void* channelBack = nullptr;
    if (fmodChannelGetUserData(&roundTrip, &channelBack) == FMOD_OK &&
        channelBack == &channelToken) {
        passed |= 1ULL << 9;
    }

    FMOD::System* owner = nullptr;
    if (fmodDSPGetSystemObject(&first, &owner) == FMOD_OK && owner == &probe) {
        passed |= 1ULL << 10;
    }

    if (fmodSystemGetSoftwareFormat(&probe, nullptr, nullptr, nullptr, nullptr, nullptr,
                                    nullptr) == FMOD_OK) {
        passed |= 1ULL << 11;
    }

    // The probe must not leak into the session's accounting.
    if (sound) fmodSoundRelease(sound);
    gStats = before;
    gStats.selfTestBits = static_cast<uint32_t>(passed);
    return passed;
}

} // namespace rr3
