#!/usr/bin/env python3
"""Host runtime verification for on-demand streaming MP3 decoding.

Compiles native-switch/source/mp3_decoder.cpp into a host shared library and
verifies rr3_mp3_stream_open / rr3_mp3_stream_sample / rr3_mp3_stream_bytes /
rr3_mp3_stream_close against rr3_mp3_decode_memory on both mono and joint-stereo
MPEG-2 Layer III streams (with and without ID3v2/ID3v1 tags), covering:
  - exact metadata parity (frames, sample_rate, channels)
  - compressed RAM footprint well below decoded PCM size
  - bit-for-bit sequential playback parity against whole-file decode
  - forward seeks, backward seeks, seek-table stride boundaries, and loop wraps
  - rejection of empty / corrupted / truncated inputs and out-of-range indices
"""
import array
import ctypes as C
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
NATIVE = ROOT / 'native-switch'
MAX_PCM = 32 << 20


class Clip(C.Structure):
    _fields_ = [
        ('samples', C.c_void_p),
        ('frames', C.c_uint32),
        ('sample_rate', C.c_uint32),
        ('channels', C.c_uint32),
    ]


def ff(args, data=None):
    return sp.run(
        ['ffmpeg', '-hide_banner', '-loglevel', 'error', *args],
        input=data, stdout=sp.PIPE, check=True,
    ).stdout


def run(lib):
    dec = lib.rr3_mp3_decode_memory
    dec.argtypes = [C.c_void_p, C.c_size_t, C.POINTER(Clip), C.c_size_t]
    dec.restype = C.c_bool

    free_pcm = lib.rr3_mp3_free
    free_pcm.argtypes = [C.POINTER(Clip)]
    free_pcm.restype = None

    s_open = lib.rr3_mp3_stream_open
    s_open.argtypes = [
        C.c_void_p, C.c_size_t,
        C.POINTER(C.c_uint32), C.POINTER(C.c_uint32), C.POINTER(C.c_uint32),
    ]
    s_open.restype = C.c_void_p

    s_sample = lib.rr3_mp3_stream_sample
    s_sample.argtypes = [
        C.c_void_p, C.c_uint32,
        C.POINTER(C.c_int16), C.POINTER(C.c_int16),
    ]
    s_sample.restype = C.c_bool

    s_bytes = lib.rr3_mp3_stream_bytes
    s_bytes.argtypes = [C.c_void_p]
    s_bytes.restype = C.c_size_t

    s_close = lib.rr3_mp3_stream_close
    s_close.argtypes = [C.c_void_p]
    s_close.restype = None

    # Safe null close
    s_close(None)
    assert s_bytes(None) == 0

    for channels in (1, 2):
        expr = '0.25*sin(2*PI*440*t)' + (
            '|0.35*sin(2*PI*887*t)' if channels == 2 else ''
        )
        raw_mp3 = ff([
            '-f', 'lavfi', '-i', f'aevalsrc={expr}:s=24000:d=1.2',
            '-codec:a', 'libmp3lame', '-b:a', '80k',
            '-write_xing', '0', '-id3v2_version', '0', '-f', 'mp3', 'pipe:1',
        ])
        tagged_mp3 = b'ID3\x04\0\0\0\0\0\x03abc' + raw_mp3 + b'TAG' + bytes(125)

        pcm = Clip()
        assert dec(tagged_mp3, len(tagged_mp3), C.byref(pcm), MAX_PCM)
        pcm_bytes = pcm.frames * pcm.channels * 2
        ref = array.array('h', C.string_at(pcm.samples, pcm_bytes))
        if sys.byteorder != 'little':
            ref.byteswap()

        out_frames = C.c_uint32(0)
        out_rate = C.c_uint32(0)
        out_ch = C.c_uint32(0)
        handle = s_open(
            tagged_mp3, len(tagged_mp3),
            C.byref(out_frames), C.byref(out_rate), C.byref(out_ch),
        )
        assert handle, f'stream open failed for {channels}ch'
        assert (out_frames.value, out_rate.value, out_ch.value) == (
            pcm.frames, pcm.sample_rate, pcm.channels,
        )

        # Streaming memory footprint must be much smaller than decoded PCM.
        stream_mem = s_bytes(handle)
        assert 0 < stream_mem < pcm_bytes // 2, (
            f'expected compressed stream footprint << PCM ({stream_mem} vs {pcm_bytes})'
        )

        left = C.c_int16(0)
        right = C.c_int16(0)

        # 1. Sequential playback across the entire stream: exact bit-for-bit parity.
        max_seq_delta = 0
        for i in range(pcm.frames):
            assert s_sample(handle, i, C.byref(left), C.byref(right))
            ref_l = ref[i * channels]
            ref_r = ref[i * channels + (1 if channels == 2 else 0)]
            d = max(abs(left.value - ref_l), abs(right.value - ref_r))
            if d > max_seq_delta:
                max_seq_delta = d
        assert max_seq_delta == 0, f'{channels}ch sequential delta={max_seq_delta}'

        # 2. Loop wrap (end -> 0) + forward seeks + backward seeks across stride boundaries.
        probe_indices = [
            0, 1, 575, 576, 577,
            pcm.frames - 1, 0,
            pcm.frames // 2,
            pcm.frames // 2 - 576,
            pcm.frames // 4,
            pcm.frames - 600,
            576 * 8, 576 * 8 + 13, 576 * 16 - 1,
            3,
        ]
        max_seek_delta = 0
        for idx in probe_indices:
            if idx < 0 or idx >= pcm.frames:
                continue
            assert s_sample(handle, idx, C.byref(left), C.byref(right))
            ref_l = ref[idx * channels]
            ref_r = ref[idx * channels + (1 if channels == 2 else 0)]
            d = max(abs(left.value - ref_l), abs(right.value - ref_r))
            if d > max_seek_delta:
                max_seek_delta = d
        assert max_seek_delta <= 1, f'{channels}ch seek delta={max_seek_delta}'

        # 3. Out-of-range index returns false cleanly.
        assert not s_sample(handle, pcm.frames, C.byref(left), C.byref(right))
        assert not s_sample(handle, pcm.frames + 1000, C.byref(left), C.byref(right))

        s_close(handle)
        free_pcm(C.byref(pcm))
        print(
            f'Stream {channels}ch 24000 Hz: {out_frames.value} frames, '
            f'stream={stream_mem}B vs pcm={pcm_bytes}B, '
            f'seq_delta={max_seq_delta}, seek_delta={max_seek_delta}'
        )

    # 4. Negative inputs must fail cleanly without leaking.
    for bad in (b'', b'junk', b'junk' + raw_mp3, raw_mp3[:-1], b'ID3' + bytes([255]) * 9):
        out_f = C.c_uint32(0)
        out_r = C.c_uint32(0)
        out_c = C.c_uint32(0)
        h = s_open(bad, len(bad), C.byref(out_f), C.byref(out_r), C.byref(out_c))
        assert not h, f'expected failure on bad input len={len(bad)}'


def main():
    build = ROOT / '.build'
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build, prefix='mp3-stream-test-') as tmp:
        dll = Path(tmp) / ('decoder.dll' if os.name == 'nt' else 'decoder.so')
        sp.run([
            'g++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-fPIC', '-shared',
            '-fno-exceptions', '-fno-rtti', '-I', str(NATIVE / 'include'),
            str(NATIVE / 'source/mp3_decoder.cpp'), '-o', str(dll),
        ], check=True)
        lib = C.CDLL(str(dll))
        try:
            run(lib)
        finally:
            if os.name == 'nt':
                import _ctypes
                _ctypes.FreeLibrary(lib._handle)
    print('PASS: streaming MP3 decoder matches whole-file PCM on sequential and seek/loop playback')


if __name__ == '__main__':
    main()
