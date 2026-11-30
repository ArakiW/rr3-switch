"""Only the outer RIFF length can be stale; never read a truncated chunk."""
from pathlib import Path
import os
import subprocess
import tempfile
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
CPP = r'''
#include "rr3/fmod_pcm_wave.hpp"
#include <cassert>
#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif
int main(int argc, char**) {
    using namespace rr3::wave;
    if (argc>1) {
        #ifdef _WIN32
        if (_setmode(_fileno(stdin), _O_BINARY) == -1) return 2;
        #endif
        uint32_t n=0;
        if (std::fread(&n,4,1,stdin)!=1 || n<44 || n>16*1024*1024) return 2;
        auto* p=static_cast<uint8_t*>(std::malloc(n));
        Clip c{}; if (!p || std::fread(p,1,n,stdin)!=n || !load({p,nullptr,n},n,c)) return 3;
        unsigned peak=0;
        for (unsigned f=0;f<c.frames;++f) for (unsigned ch=0;ch<c.channels;++ch)
            peak=std::max(peak,unsigned(std::abs(int(sample(c,f,ch)))));
        std::printf("%u\n",peak); std::free(c.data); std::free(p); return 0;
    }
    uint8_t b[] = {'R','I','F','F',0xff,0xff,0xff,0xff,'W','A','V','E',
        'f','m','t',' ',16,0,0,0,1,0,1,0,0xc0,0x5d,0,0,0x80,0xbb,0,0,2,0,16,0,
        'd','a','t','a',4,0,0,0,0x10,0x20,0x00,0x80};
    Clip c{};
    assert(load({b,nullptr,sizeof(b)},4,c));
    assert(c.frames==2 && sample(c,0,0)==0x2010 && sample(c,1,0)==-32768);
    std::free(c.data); c={};
    assert(!load({b,nullptr,sizeof(b)-1},4,c));
    assert(!load({b,nullptr,sizeof(b)},3,c));
    b[40]=8; assert(!load({b,nullptr,sizeof(b)},8,c));
    b[40]=3; assert(!load({b,nullptr,sizeof(b)},4,c));
    b[40]=4; b[4]=32; b[5]=b[6]=b[7]=0;
    assert(!load({b,nullptr,sizeof(b)},4,c));
}
'''

def check_menu(volume, exe):
    total = oversized = nonzero = 0
    with open(volume, 'rb') as src:
        hdr = struct.unpack('<10Q', src.read(80))
        assert hdr[0] == 80 and max(hdr[4], hdr[8]) < 32 << 20
        src.seek(hdr[3]); dirs = src.read(hdr[4])
        src.seek(hdr[7]); table = src.read(hdr[8]); pos = 0
        while pos < len(table):
            parent, _, at, size, _, n = struct.unpack_from('<IIQQII', table, pos)
            name = table[pos+32:pos+32+n]; pos += 32+((n+3)&~3)
            dn, = struct.unpack_from('<I', dirs, parent+20)
            if dirs[parent+24:parent+24+dn].lower()!=b'menu_sfx' or not name.lower().endswith(b'.wav'): continue
            assert 44 <= size <= 16 << 20
            src.seek(hdr[9]+at); data=src.read(size); assert len(data)==size
            proc=subprocess.run([exe,'--stdin'],input=struct.pack('<I',size)+data,capture_output=True)
            if proc.returncode: raise ValueError(f'{name!r}: decoder exit {proc.returncode}')
            total += 1; oversized += 8+struct.unpack_from('<I',data,4)[0] > size
            nonzero += int(proc.stdout.strip()) != 0
    assert total > 0
    print(f'Menu WAVs: {total} decoded, {oversized} oversized outer RIFF, {nonzero} nonzero')

if __name__ == '__main__':
    build = ROOT.parent / '.build'
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build, prefix='wave-test-') as tmp:
        exe = Path(tmp) / ('wave.exe' if os.name == 'nt' else 'wave')
        subprocess.run([os.getenv('RR3_HOST_CXX') or 'g++', '-std=c++17', '-Iinclude',
                        '-x', 'c++', '-', '-o', str(exe)], cwd=ROOT, input=CPP, text=True, check=True)
        subprocess.run([exe], check=True, timeout=10)
        if len(sys.argv)>1: check_menu(sys.argv[1],exe)
    print('PASS: stale RIFF length accepted; invalid data extent, budget or alignment rejected')
