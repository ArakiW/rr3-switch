#include "rr3/mp3_decoder.hpp"
#include <cstdlib>
#include <cstring>

#define MINIMP3_ONLY_MP3
#define MINIMP3_IMPLEMENTATION
#include "third_party/minimp3/minimp3.h"

namespace {
// Strip only recognized metadata. Never resync past junk or silently accept
// a truncated last frame. Input size is capped before narrowing to int.
bool strip_tags(const uint8_t*& p, size_t& n) {
    if (n >= 128 && !std::memcmp(p + n - 128, "TAG", 3)) n -= 128;
    if (n >= 3 && !std::memcmp(p, "ID3", 3)) {
        if (n < 10 || p[3] < 2 || p[3] > 4 || (p[6]|p[7]|p[8]|p[9]) & 128) return false;
        const size_t tag = 10u + (p[6]<<21) + (p[7]<<14) + (p[8]<<7) + p[9]
                         + ((p[3] == 4 && (p[5]&16)) ? 10u : 0u);
        if (tag > n) return false;
        p += tag;
        n -= tag;
    }
    return n != 0;
}

// Header-only pass counts exact samples before the sole heap allocation.
// The second pass decodes each frame into fixed scratch and checks the bound
// again before copying it. No allocator growth or output-size tag is trusted.
bool walk(const uint8_t* p, size_t n, size_t limit, Rr3Mp3Pcm& clip) {
    mp3dec_t decoder{};
    mp3dec_init(&decoder);
    int16_t frame[MINIMP3_MAX_SAMPLES_PER_FRAME];
    size_t used = 0;
    while (n) {
        mp3dec_frame_info_t info{};
        const int frames = mp3dec_decode_frame(&decoder, p, static_cast<int>(n),
                                                clip.samples ? frame : nullptr, &info);
        if (frames <= 0 || frames > 1152 || info.frame_offset || info.frame_bytes <= 0 ||
            size_t(info.frame_bytes) > n || info.layer != 3 || info.hz <= 0 ||
            (info.channels != 1 && info.channels != 2)) return false;
        if (clip.channels && (clip.channels != unsigned(info.channels) ||
                              clip.sample_rate != unsigned(info.hz))) return false;
        clip.sample_rate = unsigned(info.hz);
        clip.channels = unsigned(info.channels);
        const size_t bytes = size_t(frames) * clip.channels * sizeof(int16_t);
        if (bytes > limit - used) return false;
        if (clip.samples) std::memcpy(clip.samples + used / sizeof(int16_t), frame, bytes);
        used += bytes;
        p += info.frame_bytes;
        n -= info.frame_bytes;
    }
    clip.frames = static_cast<uint32_t>(used / (clip.channels * sizeof(int16_t)));
    return used && (!clip.samples || used == limit);
}
} // namespace

extern "C" bool rr3_mp3_decode_memory(const void* data, size_t size, Rr3Mp3Pcm* out, size_t budget) {
    if (!out || out->samples || !data || !size || size > RR3_MP3_MAX_INPUT_BYTES || !budget) return false;
    const auto* p = static_cast<const uint8_t*>(data);
    if (!strip_tags(p, size)) return false;
    Rr3Mp3Pcm clip{};
    if (!walk(p, size, budget < RR3_MP3_MAX_PCM_BYTES ? budget : RR3_MP3_MAX_PCM_BYTES, clip)) return false;
    const size_t bytes = size_t(clip.frames) * clip.channels * sizeof(int16_t);
    clip.samples = static_cast<int16_t*>(std::malloc(bytes));
    if (!clip.samples) return false;
    if (!walk(p, size, bytes, clip)) { std::free(clip.samples); return false; }
    *out = clip;
    return true;
}

extern "C" void rr3_mp3_free(Rr3Mp3Pcm* pcm) {
    if (pcm) { std::free(pcm->samples); *pcm = {}; }
}

struct Rr3Mp3SeekPoint {
    uint32_t byte_offset;
    uint32_t pcm_frame;
};

struct Rr3Mp3Stream {
    uint8_t* data;
    size_t size;
    uint32_t total_frames;
    uint32_t sample_rate;
    uint32_t channels;
    Rr3Mp3SeekPoint* seek_table;
    uint32_t seek_count;
    mp3dec_t decoder;
    int16_t frame_pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    uint32_t frame_start;
    uint32_t frame_len;
    size_t next_offset;
    uint32_t next_pcm_frame;
};

namespace {
constexpr uint32_t kStreamSeekStride = 8u;

bool stream_decode_next(Rr3Mp3Stream* s) {
    if (!s || s->next_offset >= s->size) {
        return false;
    }
    const size_t avail = s->size - s->next_offset;
    const int chunk = avail > 0x10000u ? 0x10000 : static_cast<int>(avail);
    mp3dec_frame_info_t info{};
    const int frames = mp3dec_decode_frame(&s->decoder, s->data + s->next_offset,
                                           chunk, s->frame_pcm, &info);
    if (info.frame_bytes <= 0 || static_cast<size_t>(info.frame_bytes) > avail ||
        info.layer != 3 || static_cast<uint32_t>(info.channels) != s->channels ||
        static_cast<uint32_t>(info.hz) != s->sample_rate) {
        s->frame_len = 0;
        s->next_offset = s->size;
        return false;
    }
    uint32_t produced = 0;
    if (frames > 0 && frames <= 1152) {
        produced = static_cast<uint32_t>(frames);
    } else if (frames == 0 && s->decoder.header[0] == 0xff) {
        // After a seek, the first 1-2 frames may lack prior bit-reservoir bytes
        // (L3_restore_reservoir returns 0 while L3_save_reservoir still primes
        // the reservoir). Advance timeline & emit silence for priming frames.
        const int expected = hdr_frame_samples(s->decoder.header);
        if (expected <= 0 || expected > 1152) {
            s->frame_len = 0;
            s->next_offset = s->size;
            return false;
        }
        produced = static_cast<uint32_t>(expected);
        std::memset(s->frame_pcm, 0,
                    static_cast<size_t>(produced) * s->channels * sizeof(int16_t));
    } else {
        s->frame_len = 0;
        s->next_offset = s->size;
        return false;
    }
    s->frame_start = s->next_pcm_frame;
    s->frame_len = produced;
    s->next_offset += static_cast<size_t>(info.frame_bytes);
    s->next_pcm_frame += produced;
    return true;
}
} // namespace

extern "C" Rr3Mp3Stream* rr3_mp3_stream_open(const void* data, size_t size,
                                             uint32_t* out_frames,
                                             uint32_t* out_sample_rate,
                                             uint32_t* out_channels) {
    if (!data || !size || size > RR3_MP3_MAX_STREAM_INPUT_BYTES) {
        return nullptr;
    }
    const auto* p = static_cast<const uint8_t*>(data);
    if (!strip_tags(p, size)) {
        return nullptr;
    }

    // Single header-only scan (pcm = nullptr skips Huffman/IMDCT/filterbank).
    mp3dec_t scan{};
    mp3dec_init(&scan);
    uint32_t total_frames = 0;
    uint32_t sample_rate = 0;
    uint32_t channels = 0;
    uint32_t mp3_frames = 0;
    size_t pos = 0;

    uint32_t seek_cap = 256;
    uint32_t seek_count = 0;
    auto* seek_table = static_cast<Rr3Mp3SeekPoint*>(
        std::malloc(seek_cap * sizeof(Rr3Mp3SeekPoint)));
    if (!seek_table) {
        return nullptr;
    }

    while (pos < size) {
        const size_t avail = size - pos;
        const int chunk = avail > 0x10000u ? 0x10000 : static_cast<int>(avail);
        mp3dec_frame_info_t info{};
        const int frames = mp3dec_decode_frame(&scan, p + pos, chunk, nullptr, &info);
        if (frames <= 0 || frames > 1152 || info.frame_offset != 0 || info.frame_bytes <= 0 ||
            static_cast<size_t>(info.frame_bytes) > avail || info.layer != 3 ||
            info.hz <= 0 || (info.channels != 1 && info.channels != 2)) {
            std::free(seek_table);
            return nullptr;
        }
        if (channels != 0 &&
            (channels != static_cast<uint32_t>(info.channels) ||
             sample_rate != static_cast<uint32_t>(info.hz))) {
            std::free(seek_table);
            return nullptr;
        }
        sample_rate = static_cast<uint32_t>(info.hz);
        channels = static_cast<uint32_t>(info.channels);

        if ((mp3_frames % kStreamSeekStride) == 0) {
            if (seek_count == seek_cap) {
                const uint32_t next_cap = seek_cap * 2u;
                auto* grown = static_cast<Rr3Mp3SeekPoint*>(
                    std::realloc(seek_table, next_cap * sizeof(Rr3Mp3SeekPoint)));
                if (!grown) {
                    std::free(seek_table);
                    return nullptr;
                }
                seek_table = grown;
                seek_cap = next_cap;
            }
            seek_table[seek_count++] = {
                static_cast<uint32_t>(pos + static_cast<size_t>(info.frame_offset)),
                total_frames
            };
        }
        total_frames += static_cast<uint32_t>(frames);
        pos += static_cast<size_t>(info.frame_bytes);
        ++mp3_frames;
    }

    if (total_frames == 0 || channels == 0 || sample_rate == 0 || seek_count == 0) {
        std::free(seek_table);
        return nullptr;
    }

    const size_t payload_bytes = pos;
    auto* copy = static_cast<uint8_t*>(std::malloc(payload_bytes));
    auto* stream = static_cast<Rr3Mp3Stream*>(std::calloc(1, sizeof(Rr3Mp3Stream)));
    if (!copy || !stream) {
        std::free(copy);
        std::free(stream);
        std::free(seek_table);
        return nullptr;
    }
    std::memcpy(copy, p, payload_bytes);
    stream->data = copy;
    stream->size = payload_bytes;
    stream->total_frames = total_frames;
    stream->sample_rate = sample_rate;
    stream->channels = channels;
    stream->seek_table = seek_table;
    stream->seek_count = seek_count;
    mp3dec_init(&stream->decoder);
    stream->frame_start = 0;
    stream->frame_len = 0;
    stream->next_offset = seek_table[0].byte_offset;
    stream->next_pcm_frame = 0;

    if (out_frames) *out_frames = total_frames;
    if (out_sample_rate) *out_sample_rate = sample_rate;
    if (out_channels) *out_channels = channels;
    return stream;
}

extern "C" bool rr3_mp3_stream_sample(Rr3Mp3Stream* s, uint32_t frame_index,
                                      int16_t* out_left, int16_t* out_right) {
    if (!out_left || !out_right) {
        return false;
    }
    if (!s || frame_index >= s->total_frames) {
        *out_left = 0;
        *out_right = 0;
        return false;
    }

    // Fast path: requested sample is inside the currently decoded MP3 frame.
    if (s->frame_len > 0 && frame_index >= s->frame_start &&
        frame_index < s->frame_start + s->frame_len) {
        const uint32_t k = (frame_index - s->frame_start) * s->channels;
        *out_left = s->frame_pcm[k];
        *out_right = s->channels == 2 ? s->frame_pcm[k + 1] : s->frame_pcm[k];
        return true;
    }

    // Need to seek if target is behind current cursor or far ahead.
    const bool near_forward =
        frame_index >= s->next_pcm_frame &&
        (frame_index - s->next_pcm_frame) <= (kStreamSeekStride * 2u * 1152u);
    if (!near_forward) {
        uint32_t lo = 0;
        uint32_t hi = s->seek_count;
        while (lo + 1 < hi) {
            const uint32_t mid = lo + (hi - lo) / 2u;
            if (s->seek_table[mid].pcm_frame <= frame_index) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        // Back up one seek entry (8 MP3 frames) to prime the bit reservoir
        // cleanly so seek transitions match full-file decoding bit-for-bit.
        const uint32_t start = lo > 0 ? lo - 1u : 0u;
        mp3dec_init(&s->decoder);
        s->next_offset = s->seek_table[start].byte_offset;
        s->next_pcm_frame = s->seek_table[start].pcm_frame;
        s->frame_start = s->next_pcm_frame;
        s->frame_len = 0;
    }

    while (s->frame_len == 0 || frame_index >= s->frame_start + s->frame_len) {
        if (!stream_decode_next(s)) {
            *out_left = 0;
            *out_right = 0;
            return false;
        }
    }

    if (frame_index >= s->frame_start && frame_index < s->frame_start + s->frame_len) {
        const uint32_t k = (frame_index - s->frame_start) * s->channels;
        *out_left = s->frame_pcm[k];
        *out_right = s->channels == 2 ? s->frame_pcm[k + 1] : s->frame_pcm[k];
        return true;
    }
    *out_left = 0;
    *out_right = 0;
    return false;
}

extern "C" size_t rr3_mp3_stream_bytes(const Rr3Mp3Stream* s) {
    return s ? s->size : 0;
}

extern "C" void rr3_mp3_stream_close(Rr3Mp3Stream* s) {
    if (!s) return;
    std::free(s->data);
    std::free(s->seek_table);
    std::free(s);
}
