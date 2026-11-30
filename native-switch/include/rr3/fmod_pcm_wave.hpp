#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Decoder for self-describing RIFF PCM only. Never reinterpret an unknown
// memory block as raw PCM based on the guest's advisory exinfo format.
namespace rr3::wave {
struct Clip {
    uint8_t* data{};
    uint32_t bytes{}, rate{}, frames{};
    unsigned channels{}, width{}, tag{};
};
inline unsigned u16(const uint8_t* p) { return unsigned(p[0]) | unsigned(p[1]) << 8; }
inline uint32_t u32(const uint8_t* p) { return u16(p) | uint32_t(u16(p+2)) << 16; }
struct Reader {
    const uint8_t* memory;
    std::FILE* file;
    uint32_t size;
    uint32_t fileBase{};
    bool read(uint32_t at, void* out, uint32_t n) const {
        if (at > size || n > size-at) return false;
        if (memory) { std::memcpy(out, memory+at, n); return true; }
        return file && std::fseek(file, long(uint64_t(fileBase)+at), SEEK_SET)==0 && std::fread(out,1,n,file)==n;
    }
};
inline bool load(Reader r, uint32_t budget, Clip& out) {
    uint8_t h[16];
    if (!r.read(0,h,12) || std::memcmp(h,"RIFF",4) || std::memcmp(h+8,"WAVE",4)) return false;
    uint32_t riff = u32(h+4);
    if (riff < 4) return false;
    // Some shipped RR3 menu files overstate only their outer RIFF length.
    // Bound parsing by the actual extent; individual chunk payloads, padding,
    // frame alignment and the complete data read are still mandatory below.
    const uint32_t end = 8 + std::min(riff, r.size - 8);
    Clip c{}; uint32_t dataAt=0;
    for (uint32_t at=12, chunks=0; at<end && chunks<256; ++chunks) {
        if (end-at<8 || !r.read(at,h,8)) return false;
        const uint32_t size=u32(h+4); at+=8;
        if (size>end-at || (size&1)>end-at-size) return false;
        if (!std::memcmp(h,"fmt ",4)) {
            if (c.tag || size<16 || !r.read(at,h,16)) return false;
            c.tag=u16(h); c.channels=u16(h+2); c.rate=u32(h+4);
            const unsigned bits=u16(h+14); c.width=bits/8;
            if (bits%8 || !c.width || c.width>4 || c.channels<1 || c.channels>2 ||
                c.rate<8000 || c.rate>96000 || u16(h+12)!=c.channels*c.width ||
                !(c.tag==1 || (c.tag==3 && c.width==4))) return false;
        } else if (!std::memcmp(h,"data",4)) {
            if (dataAt) return false;
            dataAt=at; c.bytes=size;
        }
        at+=size+(size&1);
        if (at==end && c.tag && dataAt && c.bytes && c.bytes<=budget &&
            c.bytes%(c.width*c.channels)==0) {
            c.frames=c.bytes/(c.width*c.channels);
            c.data=static_cast<uint8_t*>(std::malloc(c.bytes));
            if (!c.data || !r.read(dataAt,c.data,c.bytes)) { std::free(c.data); return false; }
            out=c; return true;
        }
    }
    return false;
}
inline int16_t sample(const Clip& c, uint32_t frame, unsigned channel) {
    const auto* p=c.data+(frame*c.channels+(c.channels==1?0:channel))*c.width;
    if (c.tag==3) {
        float f; const auto bits=u32(p); std::memcpy(&f,&bits,4);
        if (!std::isfinite(f)) return 0;
        return int16_t(std::clamp(float(f*32768.f),-32768.f,32767.f));
    }
    if (c.width==1) return int16_t((int(p[0])-128)*256);
    const int top=int(u16(p+c.width-2));
    return int16_t(top>32767?top-65536:top);
}
} // namespace rr3::wave
