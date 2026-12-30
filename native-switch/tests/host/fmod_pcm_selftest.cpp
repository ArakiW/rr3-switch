// Host-only behavioral test: exercise the real shim and capture its device bytes.
// g++ -std=c++20 -I native-switch/include <this-file> native-switch/source/mp3_decoder.cpp -o test
#include "../../source/fmod_shim.cpp"
#include <cassert>
#include <vector>
#include <thread>
#include <atomic>
#include <string>

namespace {
std::vector<int16_t> captured;
unsigned writes=0, opens=0, callbacks=0, ended=0;
FMOD::System* sys;
FMOD::Channel* voice;
int token;
bool stopInside=false;
unsigned voiceLogWrites=0;
std::vector<std::string> groupEdges, voiceRoutes;
std::atomic<bool> syncRead{false}, entered{false}, returned{false};
const char* realFile=nullptr;
uint32_t room=8192;
std::vector<uint8_t> wav={'R','I','F','F',40,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,
    1,0,1,0,0xc0,0x5d,0,0,0x80,0xbb,0,0,2,0,16,0,'d','a','t','a',4,0,0,0,0x34,0x12,0,0x80};
// Deterministic simulated render cadence; same production frame mixer.
void tick(int64_t us=64000) { StateGuard lock(stateMutex); if(!gLastUs) gLastUs=1; pumpAt(sys,gLastUs+us); }
FMOD_RESULT readPcm(FMOD::Sound* s,void* out,unsigned bytes) {
    assert(bytes && bytes<=2*7 && !(bytes%2)); void* u=nullptr;
    assert(FMOD::fmodSoundGetUserData(s,&u)==FMOD_OK && u==&token);
    const unsigned prior=writes; rr3::fmodShimPumpFrame(); FMOD::fmodSystemUpdate(sys); assert(writes==prior);
    if(syncRead.load()) {
        entered=true;
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
        while(true) { {StateGuard lock(stateMutex); if(s->retirePins) break;}
            assert(std::chrono::steady_clock::now()<deadline);std::this_thread::yield(); }
        assert(!returned.load()); // clearing/release must wait for the callback to exit
    }
    ++callbacks; auto* samples=static_cast<int16_t*>(out);
    for(unsigned i=0;i<bytes/2;++i)samples[i]=1000;
    if(stopInside) { FMOD::fmodChannelStop(voice); FMOD::fmodSoundRelease(s); }
    return FMOD_OK;
}
FMOD_RESULT channelCb(FMOD_CHANNEL* opaque,FMOD_CHANNEL_CALLBACKTYPE t,void*,void*) {
    if(t==FMOD_CHANNEL_CALLBACK_END){void* p=nullptr; FMOD::fmodChannelGetUserData(reinterpret_cast<FMOD::Channel*>(opaque),&p); assert(p==&token); ++ended;}
    return FMOD_OK;
}
}
namespace rr3 {
bool appendGuestBootLine(const char*,const char* phase,unsigned long long,unsigned long long,const char* message) {
    const bool group=!std::strcmp(phase,"phase=fmod-group");
    if (group || !std::strcmp(phase,"phase=fmod-voice")) {
        // The sink is busy until a different thread can acquire the audio state.
        // try_lock makes the regression fail immediately rather than hang the suite.
        bool available=false;
        std::thread peer([&]{if(stateMutex.try_lock()) { available=true; stateMutex.unlock(); }});
        peer.join(); assert(available);
        if(group) { groupEdges.emplace_back(message); return true; }
        if(std::strstr(message,"event=route")) voiceRoutes.emplace_back(message);
        if(!voiceLogWrites) assert(std::strstr(message,"event=play") && std::strstr(message,"paused=0"));
        ++voiceLogWrites;
    }
    return true;
}
std::FILE* guestFopen(const char* path,const char*) {
    ++opens;
    if(realFile && !std::strcmp(path,realFile)) return std::fopen(path,"rb");
    if(std::strcmp(path,"path/to/wav-in-bank")) return nullptr;
    auto* f=std::tmpfile(); assert(f); std::fputs("bank",f); std::fwrite(wav.data(),1,wav.size(),f);return f;
}
uint32_t fmodAudioOutputHeadroom() { return room; }
int weatherEffectiveMode() { return 0; }
uint32_t weatherThunderSeq() { return 0; }
float weatherEffectiveIntensity() { return 0.0f; }
uint64_t fmodAudioStubEnqueuePcmInterleaved(const int16_t* p,uint32_t frames,uint32_t ch) {
    assert(ch==2 && frames<=4096); ++writes; captured.assign(p,p+frames*2);return frames*4;
}
}
int main(int argc,char** argv){
    using namespace FMOD;
    assert(FMOD_System_Create(&sys)==FMOD_OK); fmodSystemInit(sys,100,0,nullptr);
    assert(rr3::fmodShimStats().selfTestBits==0xfff && writes==0 && opens==0);
    Sound* s=nullptr; FMOD_CREATESOUNDEXINFO i{}; i.cbsize=sizeof(i); i.length=wav.size();
    i.fileoffset=4; fmodSystemCreateSound(sys,"path/to/wav-in-bank",0x92,&i,&s);
    assert(s->sourceFrames==2 && opens==1); fmodSystemPlaySound(sys,FMOD_CHANNEL_INVALID,s,false,&voice);
    assert(!voiceLogWrites); fmodChannelSetPaused(voice,true);
    rr3::fmodShimPumpFrame(); assert(voiceLogWrites==2); // play snapshot predates pause
    fmodChannelSetPaused(voice,false);
    fmodChannelSetLoopCount(voice,0); fmodChannelSetUserData(voice,&token); fmodChannelSetCallback(voice,channelCb);
    fmodSystemUpdate(sys); assert(writes==0);
    room=0; tick(); assert(writes==0 && ended==0);
    room=2; tick(); assert((captured==std::vector<int16_t>{4660,4660,4660,4660}) && ended==0);
    room=8192; tick(); assert((captured==std::vector<int16_t>{-32768,-32768,-32768,-32768}) && ended==1);
    fmodSoundRelease(s); i.fileoffset=0;
    fmodSystemCreateSound(sys,reinterpret_cast<const char*>(wav.data()),0x10000012,&i,&s);
    assert(s->sourceFrames==2 && opens==1); fmodSoundRelease(s);
    i.length=0; fmodSystemCreateSound(sys,reinterpret_cast<const char*>(1),0x800,&i,&s);
    assert(!s->sourceFrames && opens==1);
    fmodSystemPlaySound(sys,FMOD_CHANNEL_INVALID,s,false,&voice);unsigned silent=writes; tick();assert(writes==silent); fmodSoundRelease(s);
    i.length=44; fmodSystemCreateSound(sys,reinterpret_cast<const char*>(wav.data()),0x800,&i,&s);
    assert(!s->sourceFrames); fmodSoundRelease(s);
    i.length=20000; i.numchannels=1;i.format=2;i.defaultfrequency=24000;i.decodebufferlength=7;
    i.pcmreadcallback=reinterpret_cast<void*>(readPcm); fmodSystemCreateSound(sys,nullptr,0x490,&i,&s);
    fmodSystemPlaySound(sys,FMOD_CHANNEL_INVALID,s,true,&voice); tick();assert(!callbacks);
    fmodChannelSetPaused(voice,false); tick();assert(!callbacks); // not ready until setUserData
    fmodSoundSetUserData(s,&token); fmodChannelSetVolume(voice,.5f);unsigned old=writes;
    tick(); assert(writes==old+1 && captured.size()==6144 && callbacks>1);
    for(auto x:captured) assert(x==500);
    fmodChannelSetPaused(voice,true); auto reads=callbacks; tick();assert(reads==callbacks);
    fmodChannelSetPaused(voice,false); stopInside=true;old=writes; tick(); assert(writes==old && s->released);
    auto stats=rr3::fmodShimStats(); assert(stats.mixedFrames==3076 && stats.mixNonzeroFrames==3076 && stats.mixAcceptedBytes==12304);
    assert(stats.wavLoads==2 && stats.mp3Loads==0 && stats.pcmReadCalls==callbacks);
    stopInside=false;
    for(bool release:{false,true}) {
        fmodSystemCreateSound(sys,nullptr,0x490,&i,&s);fmodSoundSetUserData(s,&token);
        fmodSystemPlaySound(sys,FMOD_CHANNEL_INVALID,s,false,&voice);
        syncRead=true;entered=false;returned=false;
        std::thread t([&]{while(!entered.load())std::this_thread::yield();
            if(release)fmodSoundRelease(s);else fmodSoundSetUserData(s,nullptr);returned=true;});
        tick();t.join();assert(returned && writes==old && !s->userData);
        if (!release) fmodSoundRelease(s);
        syncRead=false;
    }
    i.fileoffset=4;i.length=wav.size(); fmodSystemCreateSound(sys,"path/to/wav-in-bank",0x92,&i,&s);
    fmodSystemPlaySound(sys,FMOD_CHANNEL_INVALID,s,false,&voice);
    auto before=rr3::fmodShimStats(); tick(100000); auto after=rr3::fmodShimStats();
    assert(writes==old+2 && after.mixedFrames-before.mixedFrames==4800 && after.clockDroppedFrames==before.clockDroppedFrames);
    tick(250000); auto capped=rr3::fmodShimStats();
    assert(writes==old+4 && capped.mixedFrames-after.mixedFrames==8192 && capped.clockDroppedFrames-after.clockDroppedFrames==3808);
    // Parent-group mute must suppress genuinely nonzero source samples, and
    // diagnostics must distinguish that from an empty generator.
    ChannelGroup *parent=nullptr,*child=nullptr;
    fmodSystemCreateChannelGroup(sys,"master",&parent);fmodSystemCreateChannelGroup(sys,"effects",&child);
    assert(fmodChannelGroupAddGroup(parent,child)==FMOD_OK);
    assert(fmodChannelGroupAddGroup(child,parent)!=FMOD_OK);
    assert(parent->volume==1 && child->volume==1 && groupEdges.empty());
    fmodChannelGroupSetVolume(parent,0.f); fmodChannelGroupSetVolume(parent,0.f);
    fmodChannelSetChannelGroup(voice,child);
    assert(groupEdges.empty() && parent->traceZeroCaller!=0); // no I/O inside setter
    rr3::fmodShimPumpFrame();
    assert(groupEdges.size()==1 && groupEdges[0].find("from=1 to=0 chain=master:0")!=std::string::npos);
    assert(!voiceRoutes.empty() && voiceRoutes.back().find("zero=master zeroCaller=0x")!=std::string::npos &&
           voiceRoutes.back().find("chain=effects:1>master:0")!=std::string::npos);
    voice->tracePre=voice->tracePost=0;tick(2000);
    assert(voice->tracePre==32768 && voice->tracePost==0);
    for(auto x:captured)assert(x==0);
    fmodChannelGroupSetVolume(parent,.5f); fmodChannelSetVolume(voice,.5f);
    assert(fmodChannelSetLoopPoints(voice,0,2,0,2)==FMOD_OK); // only sample 0 loops
    fmodChannelSetPosition(voice,0,2);tick(2000);
    for(auto x:captured)assert(x==1165);
    for(int j=0;j<10;++j) { fmodChannelGroupSetVolume(parent,0); fmodChannelGroupSetVolume(parent,.5f); }
    rr3::fmodShimPumpFrame();
    assert(groupEdges.size()==2 && groupEdges[1].find("from=0 to=0.5 chain=master:0.5")!=std::string::npos);
    fmodSoundRelease(s);
    // Null-handle safety across every FMOD instance entry point (regression for
    // hardware crash port-nro+0x16714 / far=0x45a from fmodChannelStop(nullptr)).
    {
        unsigned u = 0, u2 = 0; int iv = 0, iv2 = 0; bool bv = false, bv2 = false;
        void* vp = nullptr; FMOD_SOUND_FORMAT sf{}; FMOD_DSP_RESAMPLER dr{};
        FMOD_OUTPUTTYPE ot{}; FMOD_OPENSTATE os{}; FMOD_VECTOR vec{};
        Sound* dummySound = reinterpret_cast<Sound*>(0x1234);
        DSP* dummyDsp = reinterpret_cast<DSP*>(0x1234);
        ChannelGroup* dummyGroup = reinterpret_cast<ChannelGroup*>(0x1234);
        DSPConnection* dummyConn = reinterpret_cast<DSPConnection*>(0x1234);
        Channel* dummyCh = reinterpret_cast<Channel*>(0x1234);
        System* dummySys = reinterpret_cast<System*>(0x1234);

        assert(fmodSystemInit(nullptr, 64, 0, nullptr) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemCreateSound(nullptr, "x", 0, nullptr, &dummySound) == FMOD_ERR_INVALID_HANDLE && dummySound == nullptr);
        dummySound = reinterpret_cast<Sound*>(0x1234);
        assert(fmodSystemCreateStream(nullptr, "x", 0, nullptr, &dummySound) == FMOD_ERR_INVALID_HANDLE && dummySound == nullptr);
        assert(fmodSystemCreateDSPByType(nullptr, static_cast<FMOD_DSP_TYPE>(0), &dummyDsp) == FMOD_ERR_INVALID_HANDLE && dummyDsp == nullptr);
        dummyDsp = reinterpret_cast<DSP*>(0x1234);
        assert(fmodSystemCreateDSP(nullptr, nullptr, &dummyDsp) == FMOD_ERR_INVALID_HANDLE && dummyDsp == nullptr);
        assert(fmodSystemCreateChannelGroup(nullptr, "g", &dummyGroup) == FMOD_ERR_INVALID_HANDLE && dummyGroup == nullptr);
        assert(fmodSystemAddDSP(nullptr, nullptr, &dummyConn) == FMOD_ERR_INVALID_HANDLE && dummyConn == nullptr);
        assert(fmodSystemGetDSPClock(nullptr, &u, &u2) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemGetDSPBufferSize(nullptr, &u, &iv) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemSetDSPBufferSize(nullptr, 1024, 4) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemGetSoftwareFormat(nullptr, &iv, &sf, &iv2, &iv, &dr, &iv2) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemSetSoftwareFormat(nullptr, 48000, sf, 2, 2, dr) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemGetOutput(nullptr, &ot) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemPlaySound(nullptr, FMOD_CHANNEL_INVALID, nullptr, false, &dummyCh) == FMOD_ERR_INVALID_HANDLE && dummyCh == nullptr);
        dummyCh = reinterpret_cast<Channel*>(0x1234);
        assert(fmodSystemPlaySound(sys, FMOD_CHANNEL_INVALID, nullptr, false, &dummyCh) != FMOD_OK && dummyCh == nullptr);
        assert(fmodSystemSetSpeakerMode(nullptr, static_cast<FMOD_SPEAKERMODE>(0)) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemSet3DNumListeners(nullptr, 1) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemSet3DListenerAttributes(nullptr, 0, &vec, &vec, &vec, &vec) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemGetVersion(nullptr, &u) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemUpdate(nullptr) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSystemRelease(nullptr) == FMOD_ERR_INVALID_HANDLE);

        dummyConn = reinterpret_cast<DSPConnection*>(0x1234);
        assert(fmodChannelGroupAddDSP(nullptr, nullptr, &dummyConn) == FMOD_ERR_INVALID_HANDLE && dummyConn == nullptr);
        assert(fmodChannelGroupAddGroup(nullptr, nullptr) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelGroupSetVolume(nullptr, 1.f) == FMOD_ERR_INVALID_HANDLE);

        assert(fmodDSPSetParameter(nullptr, 0, 1.f) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodDSPGetUserData(nullptr, &vp) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodDSPGetSystemObject(nullptr, &dummySys) == FMOD_ERR_INVALID_HANDLE && dummySys == nullptr);
        assert(fmodDSPRelease(nullptr) == FMOD_ERR_INVALID_HANDLE);

        assert(fmodSoundGetUserData(nullptr, &vp) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSoundSetUserData(nullptr, nullptr) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSoundGetOpenState(nullptr, &os, &u, &bv, &bv2) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSoundGetLength(nullptr, &u, 1) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodSoundRelease(nullptr) == FMOD_ERR_INVALID_HANDLE);

        assert(fmodChannelGetPosition(nullptr, &u, 1) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelGetUserData(nullptr, &vp) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetUserData(nullptr, nullptr) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetCallback(nullptr, channelCb) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetPosition(nullptr, 0, 1) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetFrequency(nullptr, 48000.f) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetLoopCount(nullptr, 0) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetLoopPoints(nullptr, 0, 2, 0, 2) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSet3DAttributes(nullptr, &vec, &vec) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetChannelGroup(nullptr, nullptr) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSet3DDopplerLevel(nullptr, 1.f) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSet3DMinMaxDistance(nullptr, 1.f, 10.f) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelStop(nullptr) == FMOD_ERR_INVALID_HANDLE);
        dummyConn = reinterpret_cast<DSPConnection*>(0x1234);
        assert(fmodChannelAddDSP(nullptr, nullptr, &dummyConn) == FMOD_ERR_INVALID_HANDLE && dummyConn == nullptr);
        assert(fmodChannelGetMode(nullptr, &u) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetMode(nullptr, 0) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelGetPaused(nullptr, &bv) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetPaused(nullptr, true) == FMOD_ERR_INVALID_HANDLE);
        assert(fmodChannelSetVolume(nullptr, 1.f) == FMOD_ERR_INVALID_HANDLE);
    }

    // Expanded pool capacity (>256 sounds) & FMOD Ex voice stealing (>1024 channels)
    // for 20-43 car races (Spa, Daytona Speedway, multi-race sessions).
    {
        FMOD_CREATESOUNDEXINFO mi{};
        mi.cbsize = sizeof(mi);
        mi.length = wav.size();
        std::vector<Sound*> burstSounds;
        burstSounds.reserve(300);
        for (int k = 0; k < 300; ++k) {
            Sound* bs = nullptr;
            assert(fmodSystemCreateSound(sys, reinterpret_cast<const char*>(wav.data()),
                                         0x10000012, &mi, &bs) == FMOD_OK && bs != nullptr);
            burstSounds.push_back(bs);
        }
        // Saturate all 1024 channels with paused voices, then exceed capacity and verify
        // voice stealing succeeds cleanly (never returning null or crashing).
        std::vector<Channel*> burstCh;
        burstCh.reserve(1050);
        int stolenTag = 42;
        for (int k = 0; k < 1050; ++k) {
            Channel* ch = nullptr;
            assert(fmodSystemPlaySound(sys, FMOD_CHANNEL_INVALID, burstSounds[k % burstSounds.size()],
                                       true, &ch) == FMOD_OK && ch != nullptr);
            fmodChannelSetUserData(ch, &stolenTag);
            burstCh.push_back(ch);
        }
        // Stop every channel cleanly and release all 300 sounds.
        for (Channel* ch : burstCh) {
            assert(fmodChannelStop(ch) == FMOD_OK);
        }
        for (Sound* bs : burstSounds) {
            assert(fmodSoundRelease(bs) == FMOD_OK);
        }
    }

    if(argc>1) {
        realFile=argv[1];fmodSystemCreateStream(sys,realFile,0,nullptr,&s);
        assert((s->clip.data || s->mp3Stream) && gStats.mp3Loads==1); fmodSystemPlaySound(sys,FMOD_CHANNEL_INVALID,s,false,&voice);
        fmodChannelSetPosition(voice,2000,1); auto start=rr3::fmodShimStats();tick();auto end=rr3::fmodShimStats();
        assert(end.mixNonzeroFrames>start.mixNonzeroFrames);
        std::printf("MP3 rate=%u channels=%u sourceFrames=%u mixed=%llu nonzero=%llu\n",s->defaultFrequency,s->numChannels,s->sourceFrames,
            (unsigned long long)(end.mixedFrames-start.mixedFrames),(unsigned long long)(end.mixNonzeroFrames-start.mixNonzeroFrames));
    }
    old=writes;fmodSystemRelease(sys); tick(); assert(writes==old); std::puts("PASS fmod PCM: slices/memory, source clock, userdata, pause/release/reentry, one submission, exact stereo samples");
}
