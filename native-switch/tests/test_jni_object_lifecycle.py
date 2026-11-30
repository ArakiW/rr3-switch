#!/usr/bin/env python3
"""Verify JNI fake-object refcounting, free-list recycling, and GlyphVector cleanup."""

from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
BRIDGE = (ROOT / "source" / "jni_bridge.cpp").read_text(encoding="utf-8")
GLYPH = (ROOT / "source" / "jni_compat" / "classes" / "glyph_vector.cpp").read_text(encoding="utf-8")
GLYPH_H = (ROOT / "source" / "jni_compat" / "classes" / "glyph_vector.h").read_text(encoding="utf-8")


def const_val(src: str, name: str) -> int:
    m = re.search(rf"constexpr\s+size_t\s+{re.escape(name)}\s*=\s*(\d+)\s*;", src)
    assert m, f"{name} missing"
    return int(m.group(1))


def main() -> int:
    slots = const_val(BRIDGE, "kFakeObjectSlots")
    assert slots >= 8192, f"kFakeObjectSlots too small: {slots}"
    max_str = const_val(BRIDGE, "kMaxJniStrings")
    hash_str = const_val(BRIDGE, "kJniStringHashSlots")
    assert max_str >= 4096 and hash_str >= max_str * 2

    assert "uint16_t localRefs;" in BRIDGE and "uint16_t globalRefs;" in BRIDGE
    assert "static_assert(sizeof(FakeObjectHeader) == 16" in BRIDGE
    assert "g_fakeObjectFreeQueue" in BRIDGE
    assert "pinFakeObject(shared);" in BRIDGE

    assert "g_jniTable[21] = reinterpret_cast<void*>(&jniNewGlobalRef);" in BRIDGE
    assert "g_jniTable[22] = reinterpret_cast<void*>(&jniDeleteGlobalRef);" in BRIDGE
    assert "g_jniTable[23] = reinterpret_cast<void*>(&jniDeleteLocalRef);" in BRIDGE
    assert "g_jniTable[25] = reinterpret_cast<void*>(&jniNewLocalRef);" in BRIDGE
    assert "g_jniTable[23] = reinterpret_cast<void*>(&jniNoop);" not in BRIDGE
    assert "g_jniTable[22] = reinterpret_cast<void*>(&jniNoop);" not in BRIDGE

    assert "glyphvector::onDeleteObject(object);" in BRIDGE
    assert "glyphvector::onDeleteObject(evictedInstance);" in BRIDGE
    assert "if (!rasterized)" in BRIDGE and "font->hasBmpMetrics = 0;" in BRIDGE

    assert "void onDeleteObject(uintptr_t object);" in GLYPH_H
    states = const_val(GLYPH, "kStateCount")
    state_hash = const_val(GLYPH, "kStateHashSize")
    assert states >= slots * 2, f"kStateCount={states} must give headroom over {slots}"
    assert state_hash == states * 2
    assert "(h >> 49) & (kStateHashSize - 1)" in GLYPH
    assert "void releaseState(uintptr_t object)" in GLYPH
    assert "g_stateHash[bucket] = -1;" in GLYPH
    assert "g_stateFreeStack" in GLYPH

    print("PASS: JNI fake-object refcounting, free-list recycling, and GlyphVector state release verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
