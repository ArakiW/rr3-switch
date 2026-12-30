#include "rr3/fmod_audio_stub.hpp"
#include "rr3/fmod_audout.hpp"
#include <switch.h>
#include <atomic>
#include <cstring>
#include <mutex>

namespace rr3 {
namespace {
// 16 short mixer blocks cover an 85 ms burst; cap queued latency regardless of block size.
constexpr unsigned kSlots = 16, kFrames = 4096, kFrameBudget = 8192;
enum State { Free, Ready, Sent };
struct Slot {
    alignas(4096) int16_t samples[kFrames * 2];
    AudioOutBuffer buffer{};
    std::atomic<State> state{Free};
    uint64_t generation{};
    uint32_t frames{}, nonzero{};
};
static_assert(sizeof(Slot::samples) % 4096 == 0);
Slot slots[kSlots];
std::mutex producers;
unsigned writePos{}, readPos{};
std::atomic<bool> accepting{}, quitting{}, playing{}, suspended{};
std::atomic<uint64_t> epoch{1};
UEvent wake{};
std::atomic<bool> wakeReady{};
std::atomic<unsigned> queuedFrames{};
void notify() { if (wakeReady.load()) ueventSignal(&wake); }
Thread worker{};
bool joinable{}; // start/stop have one lifecycle owner
std::atomic<uint32_t> nonzeroBlocks{}, submittedBlocks{}, releasedBlocks{}, droppedBlocks{};
std::atomic<uint64_t> accepted{}, submitted{}, released{}, rejected{}, cancelled{}, nonzero{};
std::atomic<uint32_t> rejectLock{}, rejectInactive{}, rejectInvalid{}, rejectBudget{}, rejectSlot{}, rejectExternal{};
std::atomic<uint32_t> inFlight{}, running{}, errors{}, lastError{}, errorStage{}, rate{}, channels{}, format{};
bool opened{}, started{}; // worker only; sole audout session owner

bool check(Result rc, uint32_t stage) {
    if (R_SUCCEEDED(rc)) return true;
    ++errors;
    lastError = rc;
    errorStage = stage;
    return false;
}

bool openDevice() {
    if (opened) return true;
    if (!check(audoutInitialize(), 2)) return false;
    opened = true;
    rate = audoutGetSampleRate();
    channels = audoutGetChannelCount();
    format = audoutGetPcmFormat();
    return check(rate == 48000 && channels == 2 && format == PcmFormat_Int16 ? 0 :
                 MAKERESULT(Module_Libnx, LibnxError_BadInput), 3);
}

bool setStarted(bool desired) {
    if (desired == started) return true;
    if (!check(desired ? audoutStartAudioOut() : audoutStopAudioOut(), desired ? 4 : 7)) return false;
    started = desired;
    running = desired;
    return true;
}

void closeDevice() {
    if (opened) {
        if (started) check(audoutStopAudioOut(), 7);
        audoutExit(); // closes IAudioOut BEFORE reusing any unreturned buffer
    }
    opened = started = false;
    running = 0;
    for (auto& s : slots) if (s.state.load() == Sent) {
        ++droppedBlocks;
        cancelled += s.frames;
        queuedFrames -= s.frames;
        if (s.generation) audout::onCancel(s.generation);
        s.state.store(Free);
    }
    inFlight = 0;
}

bool reap() {
    for (unsigned i = 0; i < kSlots && inFlight.load(); ++i) {
        AudioOutBuffer* tag = nullptr;
        u32 count = 0;
        if (!check(audoutGetReleasedAudioOutBuffer(&tag, &count), 6)) return false;
        if (!count) break;
        Slot* found = nullptr;
        for (auto& s : slots) if (&s.buffer == tag && s.state.load() == Sent) found = &s;
        if (!check(found && count == 1 ? 0 : MAKERESULT(Module_Libnx, LibnxError_BadInput), 6)) return false;
        const auto gen = found->generation;
        ++releasedBlocks;
        released += found->frames;
        queuedFrames -= found->frames;
        --inFlight;
        found->state.store(Free);
        if (gen && gen == epoch && !quitting) audout::onRelease(gen);
    }
    return true;
}

void work(void*) {
    uint64_t sessionEpoch = epoch.load();
    bool guestSession = false, healthy = true;
    while (!quitting && healthy) {
        const auto currentEpoch = epoch.load();
        if (sessionEpoch != currentEpoch) {
            if (guestSession) closeDevice();
            sessionEpoch = currentEpoch;
        }
        const bool wantStarted = !suspended.load(std::memory_order_acquire) &&
                                 (!guestSession || playing.load());
        if (opened && !setStarted(wantStarted)) break;
        if (opened && !reap()) break;
        if (suspended.load(std::memory_order_acquire)) {
            const auto rc = waitSingle(waiterForUEvent(&wake), UINT64_MAX);
            if (rc != KERNELRESULT(TimedOut) && !check(rc, 9)) break;
            continue;
        }
        for (unsigned i = 0; i < kSlots && !quitting; ++i) {
            Slot& s = slots[readPos];
            if (s.state.load() != Ready) break;
            if (s.generation && s.generation != epoch) {
                ++droppedBlocks;
                cancelled += s.frames;
                queuedFrames -= s.frames;
                s.state.store(Free);
            } else {
                if (s.generation && s.generation != sessionEpoch) break; // Clear raced this pass; close the old session first.
                if (s.generation && !playing) break; // allow pre-roll before PLAYING
                // The real-FMOD and shim paths are alternatives. Never mix their
                // in-flight ownership if a caller switches sources mid-session.
                if (inFlight && guestSession != (s.generation != 0)) break;
                guestSession = s.generation != 0;
                if (!openDevice() || !setStarted(true)) { healthy = false; break; }
                s.buffer = {nullptr, s.samples, sizeof(s.samples), s.frames * 4ULL, 0};
                // CPU-written / DSP-read-only DMA ring: clean dirty PCM lines to DRAM
                // without invalidating CPU L1D/L2 (Chapter 30 light_cache), avoiding
                // write-allocate cache misses on the next ring wrap.
                armDCacheClean(s.samples, s.buffer.data_size);
                if (!check(audoutAppendAudioOutBuffer(&s.buffer), 5)) { healthy = false; break; }
                ++submittedBlocks;
                if (s.nonzero) ++nonzeroBlocks;
                submitted += s.frames;
                nonzero += s.nonzero;
                ++inFlight;
                s.state.store(Sent);
            }
            readPos = (readPos + 1) % kSlots;
        }
        if (healthy && !quitting) {
            const auto rc = waitSingle(waiterForUEvent(&wake), inFlight && started ? 2000000 : UINT64_MAX);
            if (rc != KERNELRESULT(TimedOut) && !check(rc, 9)) break;
        }
    }
    std::lock_guard<std::mutex> guard(producers);
    accepting = false;
    closeDevice();
    for (auto& s : slots) if (s.state.load() == Ready) {
        ++droppedBlocks;
        cancelled += s.frames;
        queuedFrames -= s.frames;
        if (s.generation) audout::onCancel(s.generation);
        s.state.store(Free);
    }
    readPos = writePos = 0;
}
} // namespace

uint32_t fmodAudioOutputHeadroom() {
    const auto used = queuedFrames.load();
    return used < kFrameBudget ? kFrameBudget - used : 0;
}

bool fmodAudioOutputStart() {
    if (joinable) {
        if (accepting.load()) return true;
        // Worker exited after a transient audout error (e.g., sleep/wake):
        // join the terminated thread cleanly before restarting audio output.
        if (!fmodAudioOutputShutdown()) return false;
    }
    quitting = false;
    if (!wakeReady) { ueventCreate(&wake, true); wakeReady = true; }
    int audioCore = -2;
#ifdef __SWITCH__
    u64 allowedMask = 0;
    if (R_SUCCEEDED(svcGetInfo(&allowedMask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) {
        if ((allowedMask & (1ULL << 2)) != 0) audioCore = 2;
        else if ((allowedMask & (1ULL << 1)) != 0) audioCore = 1;
    }
#endif
    if (!check(threadCreate(&worker, work, nullptr, nullptr, 0x20000, 0x2c, audioCore), 1)) return false;
#ifdef __SWITCH__
    // Restrict audio worker to secondary app cores (Cores 1 & 2 only; never Core 3 / NVDRV).
    const u64 secondaryAppMask = allowedMask & 0x6ULL;
    if (audioCore >= 0 && secondaryAppMask != 0) {
        svcSetThreadCoreMask(worker.handle, audioCore, static_cast<u32>(secondaryAppMask));
    }
#endif
    accepting = true;
    if (!check(threadStart(&worker), 1)) {
        accepting = false;
        threadClose(&worker);
        return false;
    }
    joinable = true;
    return true;
}

bool fmodAudioOutputShutdown() {
    if (!joinable) return true;
    accepting = false;
    quitting = true;
    notify();
    // No free/unmap on timeout: the worker may still be in IPC or a guest callback.
    if (!check(waitSingle(waiterForThread(&worker), 500000000), 8)) return false;
    if (!check(threadClose(&worker), 8)) return false;
    joinable = false;
    return true;
}

FmodAudioOutputStats fmodAudioOutputStats() {
    return {nonzeroBlocks.load(), submittedBlocks.load(), releasedBlocks.load(), droppedBlocks.load(),
            accepted.load(), submitted.load(), released.load(), rejected.load(), cancelled.load(),
            nonzero.load(), inFlight.load(), running.load(), errors.load(), lastError.load(),
            errorStage.load(), rejectLock.load(), rejectInactive.load(), rejectInvalid.load(), rejectBudget.load(),
            rejectSlot.load(), rejectExternal.load(), rate.load(), channels.load(), format.load()};
}

namespace audout {
uint64_t generation() { return epoch.load(); }
void clear() { ++epoch; notify(); }
void setPlaying(bool value) { playing = value; notify(); }
void setSuspended(bool value) { suspended.store(value, std::memory_order_release); notify(); }
static bool refuse(std::atomic<uint32_t>& reason, uint32_t frames) {
    ++reason; ++droppedBlocks; rejected += frames; return false;
}
void reject(uint32_t frames) { refuse(rejectExternal, frames); }
bool enqueue(const void* pcm, uint32_t frames, uint32_t nch, uint64_t gen, float gain) {
    std::unique_lock<std::mutex> lock(producers, std::try_to_lock);
    if (!lock) return refuse(rejectLock, frames);
    if (!accepting) return refuse(rejectInactive, frames);
    if (!pcm || !frames || frames > kFrames || (nch != 1 && nch != 2)) return refuse(rejectInvalid, frames);
    if (queuedFrames.load() + frames > kFrameBudget) return refuse(rejectBudget, frames);
    if (slots[writePos].state.load() != Free) return refuse(rejectSlot, frames);
    auto& s = slots[writePos];
    s.frames = frames;
    s.generation = gen;
    if (nch == 2) std::memcpy(s.samples, pcm, frames * 4u);
    else for (uint32_t i = 0; i < frames; ++i) {
        int16_t v;
        std::memcpy(&v, static_cast<const unsigned char*>(pcm) + i * 2u, sizeof(v));
        s.samples[i * 2] = s.samples[i * 2 + 1] = v;
    }
    if (gain != 1.f) for (uint32_t i = 0; i < frames * 2; ++i)
        s.samples[i] = static_cast<int16_t>(s.samples[i] * gain);
    s.nonzero = 0;
    for (uint32_t i = 0; i < frames; ++i) s.nonzero += (s.samples[i*2] || s.samples[i*2+1]);
    queuedFrames += frames;
    accepted += frames;
    s.state.store(Ready);
    writePos = (writePos + 1) % kSlots;
    notify();
    return true;
}
} // namespace audout
} // namespace rr3
