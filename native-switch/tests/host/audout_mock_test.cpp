#include "rr3/fmod_audio_stub.hpp"
#include "rr3/tls_probe.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <deque>
using namespace rr3;
using namespace std::chrono_literals;
namespace rr3 { GuestTlsScope::GuestTlsScope() {} GuestTlsScope::~GuestTlsScope() {} }
namespace {
std::atomic<bool> releaseTags{}, badTag{};
std::atomic<unsigned> deviceRate{48000}, initCalls{}, exits{}, appendError{}, callbacks{}, cacheCleans{}, cacheFlushes{};
std::atomic<int> sampledLeft{}, sampledRight{};
std::deque<AudioOutBuffer*> held; // worker only
bool open{}, started{};
void await(auto predicate) {
    const auto limit = std::chrono::steady_clock::now()+2s;
    while (!predicate() && std::chrono::steady_clock::now()<limit) std::this_thread::sleep_for(1ms);
    assert(predicate());
}
template<typename F> F method(void* cell, size_t slot) {
    return reinterpret_cast<F>((*static_cast<void***>(cell))[slot]);
}
}
Result threadCreate(Thread* t,void(*fn)(void*),void* arg,void*,size_t,int,int) { t->entry=fn; t->arg=arg; return 0; }
Result threadStart(Thread* t) { t->thread=std::thread(t->entry,t->arg); return 0; }
Result threadWaitForExit(Thread* t) { t->thread.join(); return 0; }
Result threadClose(Thread*) {return 0;}
void ueventCreate(UEvent* e,bool){e->signal=false;}
void ueventSignal(UEvent* e){std::lock_guard<std::mutex> l(e->mutex);e->signal=true;e->cv.notify_one();}
Result waitSingle(UEvent* e,uint64_t ns){
    std::unique_lock<std::mutex> l(e->mutex);
    if(ns==UINT64_MAX)e->cv.wait(l,[&]{return e->signal;});
    else if(!e->cv.wait_for(l,std::chrono::nanoseconds(ns),[&]{return e->signal;}))return KERNELRESULT(TimedOut);
    e->signal=false;return 0;
}
std::atomic<bool> forceTimeout{};
Result waitSingle(Thread* t,uint64_t ns){assert(ns==500000000);if(forceTimeout)return KERNELRESULT(TimedOut);return threadWaitForExit(t);}
Result audoutInitialize() {assert(!open); open=true; ++initCalls; return 0;}
void audoutExit() {assert(open && !started); open=false; held.clear(); ++exits;}
u32 audoutGetSampleRate(){return deviceRate;}
u32 audoutGetChannelCount(){return 2;}
u32 audoutGetPcmFormat(){return 2;}
Result audoutStartAudioOut(){assert(open && !started); started=true; return 0;}
Result audoutStopAudioOut(){assert(started); started=false; return 0;}
void armDCacheFlush(void*,size_t){ ++cacheFlushes; }
void armDCacheClean(void*,size_t){ ++cacheCleans; }
Result audoutAppendAudioOutBuffer(AudioOutBuffer* b){
    assert(started && uintptr_t(b->buffer)%4096==0 && b->buffer_size%4096==0);
    assert(b->data_size>0 && b->data_size<=b->buffer_size && b->data_offset==0);
    assert(std::find(held.begin(),held.end(),b)==held.end());
    if(appendError) return appendError;
    auto* p=static_cast<int16_t*>(b->buffer); sampledLeft=p[0]; sampledRight=p[1];
    held.push_back(b); return 0;
}
Result audoutGetReleasedAudioOutBuffer(AudioOutBuffer** b,u32* n){
    *n=0;
    if (badTag && !held.empty()) { *n=1; *b=nullptr; }
    else if (releaseTags && !held.empty()) { *b=held.front(); held.pop_front(); *n=1; }
    return 0;
}
int main(){
    assert(fmodAudioOutputStart());
    assert(fmodAudioStubSelfTest()==0x3ff && initCalls==0 && fmodAudioStubStats().pcmEnqueues==0);
    int16_t p[2]={100,-123};
    assert(!fmodAudioStubEnqueuePcmInterleaved(p,4097,2));
    for(int i=0;i<16;i++) assert(fmodAudioStubEnqueuePcmInterleaved(p,1,1)==2);
    p[0]=0;
    assert(!fmodAudioStubEnqueuePcmInterleaved(p,1,1));
    assert(fmodAudioOutputStats().rejectSlot==1 && fmodAudioOutputStats().rejectBudget==0);
    await([]{return fmodAudioStubStats().outSubmitted==16;});
    assert(sampledLeft==100 && sampledRight==100 && fmodAudioStubStats().outNonzeroBuffers==16);
    releaseTags=true;
    await([]{return fmodAudioStubStats().outReleased==16;});
    assert(fmodAudioStubEnqueuePcmInterleaved(p,1,1)==2);
    await([]{return fmodAudioStubStats().outReleased==17;});
    assert(fmodAudioStubStats().outNonzeroBuffers==16);
    releaseTags=false;
    assert(fmodAudioStubEnqueuePcmInterleaved(p,1,2)==4);
    await([]{return fmodAudioStubStats().outSubmitted==18;});
    assert(cacheCleans >= 18 && cacheFlushes == 0);
    fmodAudioOutputShutdown();
    assert(exits==1 && fmodAudioStubStats().outDrops==3 && !fmodAudioOutputStats().inFlight);

    // Call through the published ABI indices, not the stub's C++ types.
    assert(fmodAudioOutputStart());
    void *engine=nullptr,*eng=nullptr,*player=nullptr,*queue=nullptr,*play=nullptr;
    assert(!slCreateEngine(&engine,0,nullptr,0,nullptr,nullptr));
    auto get=[](void* obj,const char* symbol,void** out){
        auto p=resolveVirtualAudioSymbol(virtualAudioLibraryHandle("libOpenSLES.so"),symbol);
        return method<u32(*)(void*,const void*,void**)>(obj,3)(obj,*static_cast<void**>(p),out);
    };
    assert(!get(engine,"SL_IID_ENGINE",&eng));
    u32 locator[]={0x800007bd,2}, fmt[]={2,2,44100000,16,16,3,2};
    void* src[]={locator,fmt};
    auto create=method<u32(*)(void*,void**,void*,void*,u32,const void*,const void*)>(eng,2);
    assert(create(eng,&player,src,nullptr,0,nullptr,nullptr)==9 && !player);
    fmt[2]=48000000;
    assert(!create(eng,&player,src,nullptr,0,nullptr,nullptr));
    assert(!get(player,"SL_IID_ANDROIDSIMPLEBUFFERQUEUE",&queue) && !get(player,"SL_IID_PLAY",&play));
    auto enq=method<u32(*)(void*,const void*,u32)>(queue,0);
    auto playState=method<u32(*)(void*,u32)>(play,0);
    auto reg=method<u32(*)(void*,void(*)(void*,void*),void*)>(queue,3);
    assert(!reg(queue,[](void*,void*){++callbacks;},nullptr));
    assert(!enq(queue,p,4) && !enq(queue,p,4) && enq(queue,p,4)==7);
    assert(!playState(play,3));
    await([]{return fmodAudioStubStats().outSubmitted==20;});
    assert(callbacks==0 && fmodAudioStubSelfTest()==0x3ff && callbacks==0);
    releaseTags=true;
    await([]{return callbacks==2;});
    releaseTags=false;
    assert(!enq(queue,p,4));
    await([]{return fmodAudioStubStats().outSubmitted==21;});
    assert(!method<u32(*)(void*)>(queue,1)(queue));
    await([]{return exits==2;});
    method<void(*)(void*)>(player,6)(player);
    fmodAudioOutputShutdown();
    assert(callbacks==2);

    deviceRate=44100;
    assert(fmodAudioOutputStart() && fmodAudioStubEnqueuePcmInterleaved(p,1,2));
    await([]{return exits==3;});
    fmodAudioOutputShutdown();
    assert(fmodAudioOutputStats().errorStage==3);
    deviceRate=48000; appendError=0xbeef;
    assert(fmodAudioOutputStart() && fmodAudioStubEnqueuePcmInterleaved(p,1,2));
    await([]{return exits==4;});
    fmodAudioOutputShutdown();
    assert(fmodAudioOutputStats().errorStage==5 && fmodAudioStubStats().outLastError==0xbeef);
    appendError=0; badTag=true;
    assert(fmodAudioOutputStart() && fmodAudioStubEnqueuePcmInterleaved(p,1,2));
    await([]{return exits==5;});
    fmodAudioOutputShutdown();
    assert(fmodAudioOutputStats().errorStage==6 && !fmodAudioOutputStats().inFlight);
    badTag=false;
    int16_t block[4096*2]{};
    assert(fmodAudioOutputStart());
    assert(fmodAudioStubEnqueuePcmInterleaved(block,4096,2)==16384);
    assert(fmodAudioStubEnqueuePcmInterleaved(block,4096,2)==16384);
    assert(fmodAudioOutputHeadroom()==0);
    assert(!fmodAudioStubEnqueuePcmInterleaved(block,1,2)); // frame budget, not slot capacity
    assert(fmodAudioOutputStats().rejectBudget==1 && fmodAudioOutputStats().rejectSlot==1);
    assert(fmodAudioOutputShutdown());
    forceTimeout = true;
    assert(fmodAudioOutputStart() && !fmodAudioOutputShutdown());
    assert(fmodAudioOutputStats().errorStage==8);
    forceTimeout = false;
    assert(fmodAudioOutputShutdown());
    puts("PASS audout ownership, nonzero/drop/release, mono copy, OpenSL ABI/callback/clear, self-test isolation, shutdown, format/append/tag faults");
}
