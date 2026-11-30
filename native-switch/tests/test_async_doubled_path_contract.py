#!/usr/bin/env python3
"""Contract & behavioral tests for async sdmc:/ doubled-app-root path resolution.

Regression test for the 2024 F1 opponent magenta+black checkerboard bug:
mtResourceCache::submitAsyncRead (0x11c220c) resolves a relative texture path
to "sdmc:/switch/rr3-native-rehost/.depot/..." and passes that absolute path to
mtFileStreamer -> MemoryMappedLoader (0x12a48f8) -> FileSystem::ResolveFilePath
(0x12bf4dc). Because 0x12bf698 only treats leading '/' as absolute, ba9a3c
prepends "<kAppRoot>/.depot/" again. guest_filesystem.cpp must unwrap repeated
kAppRoot prefixes while still refusing foreign doubled device prefixes with
ENOENT and traversal paths with EACCES.
"""

from pathlib import Path
import re
import subprocess
import tempfile


def find_cxx() -> str | None:
    for candidate in (
        "g++",
        r"E:\AI\RealRacing3-switch\.tools\devkitPro\msys64\ucrt64\bin\g++.exe",
        r"E:\AI\RealRacing3-switch\.tools\devkitPro\msys64\mingw64\bin\g++.exe",
    ):
        try:
            r = subprocess.run([candidate, "--version"], capture_output=True, timeout=5)
            if r.returncode == 0:
                return candidate
        except OSError:
            continue
    return None


def extract_function(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[start : i + 1]
    raise AssertionError(f"Unbalanced braces for {signature}")


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    gfs_path = root / "source" / "guest_filesystem.cpp"
    raw = gfs_path.read_bytes()
    assert b"\x00" not in raw, "guest_filesystem.cpp must not contain literal NUL bytes"
    source = raw.decode("utf-8")

    # Static placement checks
    assert "const char* unwrapDoubledAppRootPath(const char* path)" in source
    assert "bool isDoubledDevicePath(const char* path)" in source
    assert "if (const char* unwrapped = unwrapDoubledAppRootPath(path))" in source

    # Unwrap must run before mapAppRootToContent, and foreign isDoubledDevicePath
    # refusal must still guard fallthrough to host verbatim path.
    impl_pos = source.index("bool resolvePathImpl(")
    trav_pos = source.index("if (containsTraversal(path))", impl_pos)
    unwrap_pos = source.index("unwrapDoubledAppRootPath(path)", impl_pos)
    map_pos = source.index("mapAppRootToContent(path, writing, resolution)", impl_pos)
    doubled_pos = source.index("if (isDoubledDevicePath(path))", map_pos)
    assert trav_pos < unwrap_pos < map_pos < doubled_pos

    # Self-test bit 1024 must check traversal refusal, foreign doubled refusal,
    # and kAppRoot doubled unwrap equivalence.
    st_pos = source.index("uint64_t guestFilesystemSelfTest()")
    st_end = source.index("return bits;", st_pos)
    st_body = source[st_pos:st_end]
    assert "foreignDoubledRefused" in st_body
    assert "appDoubledUnwrapped" in st_body
    assert "bits |= 1024;" in st_body

    # Worker-thread safety for served texture ring (mtFileStreamer runs async).
    assert "static Mutex s_servedTextureMutex" in source
    assert "mutexLock(&s_servedTextureMutex)" in source
    assert "mutexUnlock(&s_servedTextureMutex)" in source

    # Host-compiled behavioral verification of the exact extracted C++ functions.
    unwrap_fn = extract_function(source, "const char* unwrapDoubledAppRootPath(const char* path)")
    doubled_fn = extract_function(source, "bool isDoubledDevicePath(const char* path)")

    cxx = find_cxx()
    if cxx is not None:
        harness = f"""
#include <cassert>
#include <cstring>
#include <cstdio>

static constexpr const char* kAppRoot = "sdmc:/switch/rr3-native-rehost";
static bool startsWith(const char* text, const char* prefix) {{
    return text != nullptr && prefix != nullptr &&
           std::strncmp(text, prefix, std::strlen(prefix)) == 0;
}}

{unwrap_fn}

{doubled_fn}

int main() {{
    // 1. Single normal path is untouched.
    const char* single =
        "sdmc:/switch/rr3-native-rehost/.depot/vehicles/2024_f1_haas_vf24/livery/2024_f1_haas_vf24_ext_20.etc.dds.z";
    assert(unwrapDoubledAppRootPath(single) == nullptr);
    assert(!isDoubledDevicePath(single));

    // 2. Doubled kAppRoot from ba9a3c (.depot/, apk/res/, doc/) unwraps cleanly.
    const char* doubledDepot =
        "sdmc:/switch/rr3-native-rehost/.depot/sdmc:/switch/rr3-native-rehost/.depot/vehicles/2024_f1_haas_vf24/livery/2024_f1_haas_vf24_ext_20.etc.dds.z";
    const char* u1 = unwrapDoubledAppRootPath(doubledDepot);
    assert(u1 != nullptr && std::strcmp(u1, single) == 0);
    assert(!isDoubledDevicePath(u1));

    const char* doubledApk =
        "sdmc:/switch/rr3-native-rehost/apk/res/sdmc:/switch/rr3-native-rehost/.depot/vehicles/2024_f1_haas_vf24/livery/2024_f1_haas_vf24_ext_20.etc.dds.z";
    const char* u2 = unwrapDoubledAppRootPath(doubledApk);
    assert(u2 != nullptr && std::strcmp(u2, single) == 0);

    // 3. Tripled kAppRoot unwraps to the innermost kAppRoot.
    const char* tripled =
        "sdmc:/switch/rr3-native-rehost/.depot/sdmc:/switch/rr3-native-rehost/doc/sdmc:/switch/rr3-native-rehost/doc/sv.2.dat";
    const char* u3 = unwrapDoubledAppRootPath(tripled);
    assert(u3 != nullptr && std::strcmp(u3, "sdmc:/switch/rr3-native-rehost/doc/sv.2.dat") == 0);
    assert(!isDoubledDevicePath(u3));

    // 4. Foreign device prefixes are NEVER unwrapped and remain refused.
    const char* foreignTail =
        "sdmc:/switch/rr3-native-rehost/.depot/other:/vehicles/x";
    assert(unwrapDoubledAppRootPath(foreignTail) == nullptr);
    assert(isDoubledDevicePath(foreignTail));

    const char* foreignMid =
        "sdmc:/switch/rr3-native-rehost/other:/sdmc:/switch/rr3-native-rehost/.depot/x";
    assert(unwrapDoubledAppRootPath(foreignMid) == nullptr);
    assert(isDoubledDevicePath(foreignMid));

    const char* nonAppRoot = "sdmc:/other/sdmc:/else";
    assert(unwrapDoubledAppRootPath(nonAppRoot) == nullptr);
    assert(isDoubledDevicePath(nonAppRoot));

    // 5. Inner tail with another foreign device is still caught by isDoubledDevicePath.
    const char* nestedForeign =
        "sdmc:/switch/rr3-native-rehost/.depot/sdmc:/switch/rr3-native-rehost/.depot/evil:/x";
    const char* u5 = unwrapDoubledAppRootPath(nestedForeign);
    assert(u5 != nullptr && isDoubledDevicePath(u5));

    // 6. Non-segment-aligned prefix is not unwrapped.
    const char* glued =
        "sdmc:/switch/rr3-native-rehost/.depot/xsdmc:/switch/rr3-native-rehost/.depot/y";
    assert(unwrapDoubledAppRootPath(glued) == nullptr);
    assert(isDoubledDevicePath(glued));

    std::puts("OK");
    return 0;
}}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test.cpp"
            exe = Path(td) / "test.exe"
            src.write_text(harness, encoding="utf-8")
            subprocess.run([cxx, "-std=c++17", "-O2", str(src), "-o", str(exe)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            assert "OK" in out.stdout
        print("PASS: async doubled-app-root path contract + host C++ execution tests")
    else:
        print("PASS: async doubled-app-root path static contracts (no host g++ found)")


if __name__ == "__main__":
    main()
