#!/usr/bin/env python3
"""Exercise the native HTTP worker address envelope at observed ASLR placements."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


root = Path(__file__).resolve().parents[1]
source = (root / "source/jni_compat/classes/cc_http_request.cpp").read_text(encoding="utf-8")
predicate = re.search(r"static constexpr bool inGuestProbeWindow\([^\n]+\)\n\{.*?\n\}",
                      source, re.DOTALL)
assert predicate is not None
heap_predicate = re.search(r"static bool isNativeHeapMemoryInfo\([^\n]+\)\n\{.*?\n\}",
                           source, re.DOTALL)
assert heap_predicate is not None, "isNativeHeapMemoryInfo helper missing"
code = """#include <cassert>
#include <cstddef>
#include <cstdint>
using u64 = uint64_t;
using u32 = uint32_t;
enum { Perm_R = 1, Perm_W = 2, Perm_Rw = 3 };
enum { MemType_Unmapped = 0, MemType_CodeStatic = 3, MemType_Heap = 5, MemState_Type = 0xFF };
struct MemoryInfo { u64 addr; u64 size; u32 type; u32 attr; u32 perm; u32 ipc_refcount; u32 device_refcount; u32 padding; };
static bool g_hasOverride = false;
static uintptr_t g_overrideAddr = 0;
static u64 g_overrideSize = 0;
static bool envHasHeapOverride() { return g_hasOverride; }
static void* envGetHeapOverrideAddr() { return reinterpret_cast<void*>(g_overrideAddr); }
static u64 envGetHeapOverrideSize() { return g_overrideSize; }
""" + predicate[0] + "\n" + heap_predicate[0] + """
// Low ASLR bias. Subtracting the lower extent used to wrap and reject the heap.
static_assert(inGuestProbeWindow(0x26451360e0ull, 0x8632d7000ull));
// A legitimate native heap can also fall far below the image, outside the
// ordinary probe envelope. Such a worker must pass the independent heap check.
static_assert(!inGuestProbeWindow(0x467c32a960ull, 0x7d25836000ull));
// Standalone NSP on Firmware 23.5.0: AliasCode bias 0x760c19f000, MemType_Heap worker 0x58809f47a0.
static_assert(!inGuestProbeWindow(0x58809f47a0ull, 0x760c19f000ull));
static_assert(inGuestProbeWindow(0x211576a440ull, 0x210789e000ull));
static_assert(inGuestProbeWindow(0x1000000000ull, 0x2000000000ull));
static_assert(!inGuestProbeWindow(0xfffffffffull, 0x2000000000ull));
static_assert(!inGuestProbeWindow(0xa000000000ull, 0x2000000000ull));
static_assert(inGuestProbeWindow(0xffffffffffffffffull, 0xffffffffffff0000ull));

int main() {
    // 1. Standalone NSP (envHasHeapOverride() == false): MemType_Heap + Perm_Rw accepted.
    g_hasOverride = false;
    MemoryInfo nsoHeap{0x586ef00000ull, 0x20000000ull, MemType_Heap, 0, Perm_Rw, 0, 0, 0};
    assert(isNativeHeapMemoryInfo(0x58809f47a0ull, 8, nsoHeap));
    // Unmapped or read-only or non-heap pages must be rejected.
    MemoryInfo unmapped{0x3a00000000ull, 0x1000000ull, MemType_Unmapped, 0, 0, 0, 0, 0};
    assert(!isNativeHeapMemoryInfo(0x3a00000000ull, 8, unmapped));
    MemoryInfo roHeap{0x586ef00000ull, 0x20000000ull, MemType_Heap, 0, Perm_R, 0, 0, 0};
    assert(!isNativeHeapMemoryInfo(0x58809f47a0ull, 8, roHeap));
    MemoryInfo codeSeg{0x586ef00000ull, 0x20000000ull, MemType_CodeStatic, 0, Perm_Rw, 0, 0, 0};
    assert(!isNativeHeapMemoryInfo(0x58809f47a0ull, 8, codeSeg));
    // 2. hbloader NRO (envHasHeapOverride() == true): must stay within override bounds.
    g_hasOverride = true;
    g_overrideAddr = 0x4670000000ull;
    g_overrideSize = 0x10000000ull;
    MemoryInfo nroHeap{0x4670000000ull, 0x10000000ull, MemType_Heap, 0, Perm_Rw, 0, 0, 0};
    assert(isNativeHeapMemoryInfo(0x467c32a960ull, 8, nroHeap));
    assert(!isNativeHeapMemoryInfo(0x58809f47a0ull, 8, nsoHeap));
    return 0;
}
"""
compiler = os.environ.get("RR3_HOST_CXX") or shutil.which("g++") or shutil.which("clang++")
assert compiler, "a C++ compiler is required to exercise the production predicate"
with tempfile.TemporaryDirectory(prefix="rr3-worker-aslr-") as directory:
    case = Path(directory) / "test.cpp"
    exe = Path(directory) / ("test.exe" if os.name == "nt" else "test")
    case.write_text(code, encoding="utf-8")
    subprocess.run([compiler, "-std=c++20", str(case), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: Cloudcell worker probe covers NRO override and standalone NSO MemType_Heap ASLR placements")
