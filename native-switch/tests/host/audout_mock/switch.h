#pragma once
// Only the ABI used by fmod_audout.cpp/tls_probe.hpp; not a device emulator.
#include <cstdint>
#include <cstddef>
#include <thread>
#include <mutex>
#include <condition_variable>
using Result = uint32_t;
using u32 = uint32_t;
struct MemoryInfo {};
struct UEvent { std::mutex mutex; std::condition_variable cv; bool signal{}; };
#define KERNELRESULT(x) 0xea01u
void ueventCreate(UEvent*,bool);
void ueventSignal(UEvent*);
inline UEvent* waiterForUEvent(UEvent* e){return e;}
Result waitSingle(UEvent*,uint64_t);
struct Thread { std::thread thread; void (*entry)(void*); void* arg; };
struct AudioOutBuffer { AudioOutBuffer* next; void* buffer; uint64_t buffer_size, data_size, data_offset; };
enum { PcmFormat_Int16 = 2, Module_Libnx = 345, LibnxError_BadInput = 11 };
#define R_SUCCEEDED(x) ((x)==0)
#define MAKERESULT(m,d) (((d)<<9)|(m))
inline Thread* waiterForThread(Thread* t){return t;}
Result waitSingle(Thread*,uint64_t);
Result threadCreate(Thread*,void(*)(void*),void*,void*,size_t,int,int);
Result threadStart(Thread*);
Result threadWaitForExit(Thread*);
Result threadClose(Thread*);
void svcSleepThread(int64_t);
Result audoutInitialize();
void audoutExit();
u32 audoutGetSampleRate();
u32 audoutGetChannelCount();
u32 audoutGetPcmFormat();
Result audoutStartAudioOut();
Result audoutStopAudioOut();
Result audoutAppendAudioOutBuffer(AudioOutBuffer*);
Result audoutGetReleasedAudioOutBuffer(AudioOutBuffer**,u32*);
void armDCacheFlush(void*,size_t);
void armDCacheClean(void*,size_t);
