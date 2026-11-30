"""Exercise the production guest-lock adapter with a contended host mutex."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


source = Path(__file__).resolve().parents[1] / "source/pthread_bridge.cpp"
text = source.read_text(encoding="utf-8")
start = text.index("int guestPthreadMutexLock(")
end = text.index("int guestPthreadMutexTryLock(", start)
lock = text[start:end]
assert "svcSleepThread" not in lock

fixture = r"""
#include <atomic>
#include <cassert>
#include <cerrno>
#include <pthread.h>
#include <thread>

#define CENSUS_IMPORT(site) ((void)0)
static std::atomic<unsigned> contended{0};
static std::atomic<unsigned> acquired{0};

void noteMutexWait(void*, const void*) {}
void guestViewTraceSyncBlocked(const char*, unsigned) {}
void mutexNoteContended(void*, uint64_t count) { contended += count; }
void mutexNoteAcquire(void*, const void*) { ++acquired; }
int getMutex(void* mutex, pthread_mutex_t** host) {
    if (!mutex) return EINVAL;
    *host = static_cast<pthread_mutex_t*>(mutex);
    return 0;
}
"""

checks = r"""
int main() {
    pthread_mutex_t host{};
    assert(pthread_mutex_init(&host, nullptr) == 0);
    assert(guestPthreadMutexLock(nullptr) == EINVAL);
    assert(guestPthreadMutexLock(&host) == 0);
    assert(acquired == 1 && contended == 0);

    std::thread waiter([&] {
        assert(guestPthreadMutexLock(&host) == 0);
        assert(pthread_mutex_unlock(&host) == 0);
    });
    while (contended == 0) std::this_thread::yield();
    assert(acquired == 1);
    assert(pthread_mutex_unlock(&host) == 0);
    waiter.join();
    assert(acquired == 2 && contended == 1);
    assert(pthread_mutex_destroy(&host) == 0);

    pthread_mutexattr_t attributes{};
    assert(pthread_mutexattr_init(&attributes) == 0);
    assert(pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE) == 0);
    assert(pthread_mutex_init(&host, &attributes) == 0);
    assert(guestPthreadMutexLock(&host) == 0);
    assert(guestPthreadMutexLock(&host) == 0);
    assert(pthread_mutex_unlock(&host) == 0);
    assert(pthread_mutex_unlock(&host) == 0);
    assert(acquired == 4 && contended == 1);
    assert(pthread_mutex_destroy(&host) == 0);
    assert(pthread_mutexattr_destroy(&attributes) == 0);
}
"""

compiler = os.getenv("CXX") or shutil.which("g++") or shutil.which("clang++")
assert compiler, "a C++ compiler is required"
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory)
    cpp = path / "guest_mutex.cpp"
    executable = path / "guest_mutex.exe"
    cpp.write_text(fixture + lock + checks, encoding="utf-8")
    subprocess.run([compiler, "-std=c++17", "-pthread", str(cpp), "-o", str(executable)],
                   check=True)
    subprocess.run([str(executable)], check=True, timeout=10)
print("PASS: fast, contended and recursive guest mutex acquisitions")
