"""Exercise the production draw hooks with a GL double and mapped client memory."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def test_indexed_draw_probe():
    probe = (ROOT / 'source/gfx/gfx_text_probe.cpp').read_text(encoding='utf-8')
    gles = (ROOT / 'source/gfx/gfx_gles.cpp').read_text(encoding='utf-8')
    mappings = probe[probe.index('size_t clientReadableBytes('):probe.index('// The rectangle of the framebuffer')]
    policy = probe[probe.index('unsigned long long g_pngCaptures'):probe.index('void captureSameInstantPng()')]
    hooks = probe[probe.index('void gfxTextProbeDraw(GLenum'):probe.index('void probeDrawImpl(GLenum mode',
                  probe.index('void gfxTextProbeDraw(GLenum'))]
    wrapper = gles[gles.index('extern "C" void __wrap_glDrawElements(GLenum'):gles.index('// ---- string-only names')]

    fixture = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <climits>
#include <vector>

using GLuint = unsigned;
using GLenum = unsigned;
using GLint = int;
using GLsizei = int;
using u32 = uint32_t;
using u64 = uint64_t;
enum { GL_TRIANGLES = 4, GL_UNSIGNED_BYTE = 0x1401, GL_UNSIGNED_SHORT = 0x1403,
       GL_UNSIGNED_INT = 0x1405, GL_ELEMENT_ARRAY_BUFFER_BINDING = 0x8895, Perm_R = 1 };
struct MemoryInfo { u64 addr; u64 size; unsigned perm; };
static std::vector<MemoryInfo> regions;
unsigned queries = 0;
unsigned svcQueryMemory(MemoryInfo* dst, u32*, uintptr_t address) {
    ++queries;
    for (const auto& region : regions) {
        if (address >= region.addr && address - region.addr < region.size) {
            *dst = region;
            return 0;
        }
    }
    return 1;
}
#define R_FAILED(rc) ((rc) != 0)

struct ProbeConfig {
    bool detail = false;
    bool pngWindow = false;
    unsigned long long pngFrom = 0, pngTo = 0, pngEvery = 1, pngMax = 60;
} config;
bool perCall;
unsigned long long frame;
const ProbeConfig& probeConfig() { return config; }
bool gfxPerCallLog() { return perCall; }
unsigned long long gfxFrameCount() { return frame; }
constexpr unsigned g_currentProgram = 17;
constexpr unsigned kMaxVertices = 8;
struct PendingReport { bool active = false; } g_pending;
GLint elementBuffer = 0;
unsigned glQueries, censusDraws, gpuDraws, readbacks;
GLenum receivedMode, receivedType;
GLsizei receivedCount;
const void* receivedIndices;
std::vector<int> sampled;
bool gfxNullActive() { return false; }
void gfxNoteVoidCall() { assert(false); }
void gfxNoteDrawElements() {}
void syncNextParamsForCurrentDraw() {}
void censusNoteDraw(GLuint program) { assert(program == 17); ++censusDraws; }
void glGetIntegerv(GLenum name, GLint* value) {
    assert(name == GL_ELEMENT_ARRAY_BUFFER_BINDING);
    ++glQueries;
    *value = elementBuffer;
}
void probeDrawImpl(GLenum mode, GLsizei count, const int* vertices, bool indexed) {
    assert(mode == GL_TRIANGLES);
    sampled.assign(vertices, vertices + count);
    g_pending.active = indexed;
}
void __real_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    ++gpuDraws;
    receivedMode = mode;
    receivedCount = count;
    receivedType = type;
    receivedIndices = indices;
}
void gfxTextProbeDrawFinished() { if (g_pending.active) ++readbacks; }
'''

    checks = r'''
int main() {
    const auto draw = [](GLsizei count, GLenum type, const void* indices) {
        const unsigned seen = censusDraws, submitted = gpuDraws;
        __wrap_glDrawElements(GL_TRIANGLES, count, type, indices);
        assert(censusDraws == seen + 1 && gpuDraws == submitted + 1);
        assert(receivedMode == GL_TRIANGLES && receivedCount == count &&
               receivedType == type && receivedIndices == indices);
    };
    auto* offset = reinterpret_cast<const void*>(0x9b244);
    g_pending.active = true;
    draw(6, GL_UNSIGNED_SHORT, offset); // Default: census and GL, no diagnostics.
    assert(glQueries == 0 && queries == 0 && sampled.empty() && readbacks == 0);

    config.detail = true;
    elementBuffer = 12;
    draw(6, GL_UNSIGNED_SHORT, offset);
    assert(glQueries == 1 && queries == 0 && sampled.empty() && readbacks == 0);
    const uint8_t bytes[] = {7, 1, 0};
    draw(3, GL_UNSIGNED_BYTE, bytes);  // A numerically mapped pointer remains an EBO offset.
    draw(6, GL_UNSIGNED_SHORT, nullptr); // Buffer-relative offset zero.
    assert(glQueries == 3 && queries == 0 && sampled.empty());

    elementBuffer = 0;
    draw(6, GL_UNSIGNED_SHORT, offset);  // Unmapped CPU address also skips diagnostics.
    assert(glQueries == 4 && queries == 1 && sampled.empty() && readbacks == 0);
    draw(3, 0, bytes);
    assert(queries == 1 && sampled.empty());
    assert(!clientSpanReadable(UINTPTR_MAX - 8, 12) && queries == 1);

    regions = {{reinterpret_cast<uintptr_t>(bytes), sizeof(bytes), Perm_R}};
    draw(3, GL_UNSIGNED_BYTE, bytes);
    assert(sampled == (std::vector<int>{7, 1, 0}) && readbacks == 1);
    const uint16_t shorts[] = {1, 259, 9, 1024, 8, 7};
    const uintptr_t start = reinterpret_cast<uintptr_t>(shorts);
    regions = {{start, 7, Perm_R}, {start + 7, sizeof(shorts) - 7, 0}};
    draw(6, GL_UNSIGNED_SHORT, shorts); // The start is readable, the end is not.
    assert(sampled == (std::vector<int>{7, 1, 0}) && readbacks == 1);
    regions[1].perm = Perm_R;
    draw(6, GL_UNSIGNED_SHORT, shorts);
    assert(sampled == (std::vector<int>{1, 259, 9, 1024, 8, 7}) && readbacks == 2);

    const uint32_t words[] = {0x1000, 0x10000, INT_MAX, UINT32_MAX};
    regions = {{reinterpret_cast<uintptr_t>(words), sizeof(words), Perm_R}};
    draw(3, GL_UNSIGNED_INT, words);
    assert(sampled == (std::vector<int>{0x1000, 0x10000, INT_MAX}) && readbacks == 3);
    draw(4, GL_UNSIGNED_INT, words);
    assert(readbacks == 3);

    config.detail = false;
    config.pngWindow = true;
    config.pngFrom = 4;
    config.pngTo = 8;
    config.pngEvery = 2;
    frame = 5;
    gfxTextProbeDraw(GL_TRIANGLES, 2, 3);
    assert(sampled.front() == 0x1000);
    frame = 6;
    gfxTextProbeDraw(GL_TRIANGLES, 2, 3);
    assert(sampled == (std::vector<int>{2, 3, 4}));
    config.pngMax = 0;
    gfxTextProbeDraw(GL_TRIANGLES, 4, 3);
    assert(sampled.front() == 2);
    perCall = true;
    gfxTextProbeDraw(GL_TRIANGLES, 4, 3);
    assert(sampled == (std::vector<int>{4, 5, 6}));
}
'''

    compiler = os.getenv('RR3_HOST_CXX') or shutil.which('g++') or shutil.which('clang++')
    if not compiler:
        raise RuntimeError('Set RR3_HOST_CXX to a host C++ compiler')
    with tempfile.TemporaryDirectory() as tmp:
        executable = Path(tmp) / ('draw-probe.exe' if os.name == 'nt' else 'draw-probe')
        subprocess.run([compiler, '-std=c++17', '-x', 'c++', '-', '-o', str(executable)],
                       input=fixture + mappings + policy + hooks + wrapper + checks,
                       text=True, check=True)
        subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == '__main__':
    test_indexed_draw_probe()
    print('PASS: draw census and GL submission survive EBO offsets, invalid client spans and disabled diagnostics')
