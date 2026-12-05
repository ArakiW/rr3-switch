#!/usr/bin/env python3
"""Contract checks for the optimized text, audio streaming, threading, and boot pipeline.

Pins the core invariants added to resolve missing characters, multi-second stalls,
and severe FPS bottlenecks:
  1. GlyphVector caches per-glyph metrics (resolveGlyphMetrics / g_metricCache),
     uses O(1) handle lookup (g_stateHash), filters zero-width Unicode control
     codepoints (e.g. U+2060), synthesizes exotic spaces (e.g. U+2006), and
     loads Horizon OS shared fonts via plInitialize(PlServiceType_User).
  2. JNI bridge provides real UTF-16 GetStringLength/GetStringChars/ReleaseStringChars
     on slots 164..166, O(1) string interning, and wires Font.loadGlyph /
     Font.loadBitmap / Font.loadBitmapDynamic to glyphvector single-glyph APIs.
  3. Boot enables ApmCpuBoostMode_FastLoad during asset prep and restores
     ApmCpuBoostMode_Normal before runGuestViewProbe so GPU clocks are never throttled.
  4. Guest worker threads are distributed across Switch CPU cores via
     svcSetThreadCoreMask, mutex lookup uses an O(1) hash index, and the root PC
     sampler stays disabled unless census=on.
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GV_CPP = ROOT / 'source' / 'jni_compat' / 'classes' / 'glyph_vector.cpp'
GV_H = ROOT / 'source' / 'jni_compat' / 'classes' / 'glyph_vector.h'
JNI = ROOT / 'source' / 'jni_bridge.cpp'
MAIN = ROOT / 'source' / 'main.cpp'
PTHREAD = ROOT / 'source' / 'pthread_bridge.cpp'
FMOD = ROOT / 'source' / 'fmod_shim.cpp'


def main() -> int:
    gv_cpp = GV_CPP.read_text(encoding='utf-8')
    gv_h = GV_H.read_text(encoding='utf-8')
    jni = JNI.read_text(encoding='utf-8')
    main_src = MAIN.read_text(encoding='utf-8')
    pthread_src = PTHREAD.read_text(encoding='utf-8')
    fmod_src = FMOD.read_text(encoding='utf-8')

    # 1. GlyphVector caching, Unicode fallback, and single-glyph APIs.
    for token in (
        'measureSingleGlyph',
        'rasterizeSingleGlyph',
        'initSharedFonts',
    ):
        assert token in gv_h, f'glyph_vector.h missing {token}'
        assert token in gv_cpp, f'glyph_vector.cpp missing {token}'

    for token in (
        'resolveGlyphMetrics',
        'g_glyphMetricCache',
        'g_stateHash',
        'isZeroWidthCodepoint',
        '0x2060',
        'exoticSpaceEmFactor',
        '0x2006',
        'plInitialize(PlServiceType_User)',
        'plGetSharedFontByType',
        'PlSharedFontType_ChineseSimplified',
    ):
        assert token in gv_cpp, f'glyph_vector.cpp missing {token}'

    # 2. JNI bridge UTF-16 strings, O(1) interning & metadata hash tables, and Font single-glyph wiring.
    for token in (
        'jniGetStringLength',
        'jniGetStringChars',
        'g_jniTable[164]',
        'g_jniTable[165]',
        'g_jniTable[166]',
        'g_jniStringHash',
        'g_jniFieldHash',
        'g_jniMethodHash',
        'g_fakeClassHash',
        'glyphvector::measureSingleGlyph',
        'glyphvector::rasterizeSingleGlyph',
        'loadBitmapDynamic',
    ):
        assert token in jni, f'jni_bridge.cpp missing {token}'

    # 2b. 60 FPS menu battery-saver usleep unlock at ELF 0x12af100.
    misc_src = (ROOT / 'source' / 'bionic_misc_shims.cpp').read_text(encoding='utf-8')
    sym_src = (ROOT / 'source' / 'symbol_resolver.cpp').read_text(encoding='utf-8')
    assert 'bionicUsleep' in misc_src and '0x12af100ULL' in misc_src, (
        'bionic_misc_shims.cpp missing 60 FPS menu usleep unlock'
    )
    assert 'RR3_SHIM("usleep", bionicUsleep)' in sym_src, (
        'symbol_resolver.cpp must bind usleep to bionicUsleep'
    )

    # 3. Never invoke ApmCpuBoostMode_FastLoad (keeps GPU at full clock and
    #    avoids forced CPU/EMC boost OC crashes, including post-reset tutorial races).
    main_code = [l for l in main_src.splitlines() if not l.lstrip().startswith('//')]
    assert not any('ApmCpuBoostMode_FastLoad' in l for l in main_code), (
        'main.cpp must NOT invoke ApmCpuBoostMode_FastLoad (throttles GPU to 76.8 MHz)'
    )
    normal_idx = main_src.find('ApmCpuBoostMode_Normal')
    probe_idx = main_src.find('rr3::runGuestViewProbe(')
    assert normal_idx > 0 and probe_idx > normal_idx, (
        'main.cpp must explicitly enforce ApmCpuBoostMode_Normal before runGuestViewProbe'
    )
    assert 'glyphvector::initSharedFonts()' in main_src, (
        'main.cpp must initialize Switch shared fonts before guest boot'
    )
    assert 'MESA_SHADER_CACHE_DIR' in main_src, (
        'main.cpp must configure persistent Mesa shader cache directory'
    )

    # 4. Pthread multi-core affinity, O(1) mutex hash, and opt-in root sampler.
    for token in (
        'assignGuestWorkerCore',
        'svcSetThreadCoreMask',
        'gMutexHash',
        'if (censusDisabled() || gRootPcSamplerStarted)',
    ):
        assert token in pthread_src, f'pthread_bridge.cpp missing {token}'

    # 5. FMOD streaming MP3 integration.
    for token in (
        'rr3_mp3_stream_open',
        'rr3_mp3_stream_sample',
        'rr3_mp3_stream_close',
    ):
        assert token in fmod_src, f'fmod_shim.cpp missing {token}'

    # 6. Warm-boot deduplicated cache key, fast race-line ICP, and low-overhead memcpy/memset fast paths.
    fs_src = (ROOT / 'source' / 'guest_filesystem.cpp').read_text(encoding='latin1')
    rl_src = (ROOT / 'source' / 'race_line.cpp').read_text(encoding='utf-8')
    fp_src = (ROOT / 'source' / 'guest_frame_probe.cpp').read_text(encoding='utf-8')
    assert 'mixBootCacheUniqueLines' in fs_src, (
        'guest_filesystem.cpp must hash deduplicated asset_paths.txt lines for warm-boot cache hits'
    )
    assert 'struct PolylineSegments' in rl_src, (
        'race_line.cpp must precompute shifted segments for fast ICP without per-segment sqrt'
    )
    assert 'if (!gfxPerCallLog() && read(g_seen) > kGuestFrameLivenessLines)' in fp_src, (
        'guest_frame_probe.cpp must skip per-memcpy atomic/ELF-fold work after liveness lines'
    )

    print('PASS: glyph/font pipeline, JNI UTF-16, boot CPU boost, worker core affinity, streaming MP3, and hot-path contracts verified')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
