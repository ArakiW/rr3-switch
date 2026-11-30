"""Run with Python 3, g++ and ffmpeg. Optionally pass the local hybrid core.romfs.
No game data is needed for the default independent reference/negative tests.
"""
import array
import ctypes as C
import os
from pathlib import Path
import struct
import subprocess as sp
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
NATIVE = ROOT / 'native-switch'
MAX = 32 << 20


class Clip(C.Structure):
    _fields_ = [('samples', C.c_void_p), ('frames', C.c_uint32),
                ('sample_rate', C.c_uint32), ('channels', C.c_uint32)]


def ff(args, data=None):
    return sp.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', *args],
                  input=data, stdout=sp.PIPE, check=True).stdout


def tracks(path):
    want = {b'LoadingScreen.mp3': 534240, b'Menu_Music.mp3': 1361520}
    with Path(path).open('rb') as stream:
        header = struct.unpack('<10Q', stream.read(80))
        assert header[0] == 80 and header[8] < 32 << 20
        stream.seek(header[7])
        table = stream.read(header[8])
        pos = 0
        while pos < len(table):
            _, _, offset, size, _, length = struct.unpack_from('<IIQQII', table, pos)
            name = table[pos+32:pos+32+length]
            pos += 32 + ((length + 3) & ~3)
            if name in want:
                assert size == want.pop(name)
                stream.seek(header[9] + offset)
                yield name.decode(), stream.read(size)
        assert not want, want


def run(lib, volume=None):
    dec = lib.rr3_mp3_decode_memory
    dec.argtypes = [C.c_void_p, C.c_size_t, C.POINTER(Clip), C.c_size_t]
    dec.restype = C.c_bool
    free = lib.rr3_mp3_free
    free.argtypes = [C.POINTER(Clip)]
    free.restype = None
    pcm = Clip()
    def decode(blob, budget=MAX):
        return dec(blob, len(blob), C.byref(pcm), budget)
    def release():
        free(C.byref(pcm))
        free(C.byref(pcm))
        assert not any((pcm.samples, pcm.frames, pcm.sample_rate, pcm.channels))

    for channels in (1, 2):
        expr = '0.22*sin(2*PI*440*t)' + ('|0.34*sin(2*PI*913*t)' if channels == 2 else '')
        blob = ff(['-f','lavfi','-i',f'aevalsrc={expr}:s=24000:d=0.9', '-codec:a','libmp3lame',
                   '-b:a','80k','-write_xing','0','-id3v2_version','0','-f','mp3','pipe:1'])
        assert blob[0] == 255 and (blob[1] >> 1) & 15 == 9  # MPEG-2 Layer III
        if channels == 2: assert blob[3] >> 6 == 1  # joint stereo
        reference = ff(['-f','mp3','-i','pipe:0','-f','s16le','pipe:1'], blob)
        assert decode(blob, len(reference))
        assert (pcm.frames, pcm.sample_rate, pcm.channels) == (len(reference)//(2*channels),24000,channels)
        raw = C.string_at(pcm.samples, len(reference))
        got, ref = array.array('h',raw), array.array('h',reference)
        if sys.byteorder != 'little': ref.byteswap()
        delta = max(abs(a-b) for a,b in zip(got,ref))
        assert max(got) > 1000 and delta <= 2, delta
        assert not decode(blob)  # occupied output stays intact
        assert C.string_at(pcm.samples, len(reference)) == raw
        release()
        assert decode(b'ID3\x04\0\0\0\0\0\x03abc' + blob + b'TAG'+bytes(125))
        release()
        assert not decode(blob,len(reference)-1)
        print(f'FFmpeg reference: {channels}ch 24000 Hz, {len(got)//channels} frames, max delta {delta} LSB')
    for bad in (b'', b'junk', b'junk'+blob, blob[:-1], blob+b'junk', b'ID3'+bytes([255])*9):
        assert not decode(bad)
    assert not dec(blob, (8<<20)+1, C.byref(pcm), MAX)
    assert not decode(blob,0) and not pcm.samples
    # Reuse complete frames to exceed the global decoded-byte limit while
    # remaining under the input cap. Raising the caller budget must not bypass it.
    expanded = blob * (MAX//len(reference)+1)
    assert len(expanded) < 8<<20 and not decode(expanded,2*MAX)
    if volume:
        for name, blob in tracks(volume):
            assert decode(blob), name
            assert (pcm.sample_rate, pcm.channels) == (24000,2)
            size = pcm.frames * 4
            raw = C.string_at(pcm.samples, size)
            peak = max(array.array('h',raw))
            assert peak > 256
            print(f'{name}: {len(blob)} B -> {pcm.frames} frames, {size} PCM bytes, peak {peak}')
            release()


def main(volume=None):
    build = ROOT / '.build'
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build, prefix='mp3-test-') as tmp:
        dll = Path(tmp) / ('decoder.dll' if os.name=='nt' else 'decoder.so')
        sp.run(['g++','-std=c++17','-O2','-Wall','-Wextra','-fPIC','-shared',
                '-fno-exceptions','-fno-rtti','-I',str(NATIVE/'include'),
                str(NATIVE/'source/mp3_decoder.cpp'),'-o',str(dll)],check=True)
        lib = C.CDLL(str(dll))
        try:
            run(lib, volume)
        finally:
            if os.name == 'nt':
                import _ctypes
                _ctypes.FreeLibrary(lib._handle)
    print('PASS')


if __name__ == '__main__':
    main(*sys.argv[1:])
