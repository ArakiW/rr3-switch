#pragma once
#include <cstddef>
#include <cstdint>

constexpr std::size_t RR3_MP3_MAX_INPUT_BYTES = 8u << 20;
constexpr std::size_t RR3_MP3_MAX_PCM_BYTES = 32u << 20;
constexpr std::size_t RR3_MP3_MAX_STREAM_INPUT_BYTES = 16u << 20;

struct Rr3Mp3Pcm {
    std::int16_t* samples{};       // malloc-owned, interleaved, native endian
    std::uint32_t frames{};        // per channel; bytes = frames * channels * 2
    std::uint32_t sample_rate{};
    std::uint32_t channels{};      // mono or stereo; no resampling
};

struct Rr3Mp3Stream;

// Synchronous whole-file decode; call outside the audio callback. Input must
// remain immutable for the call; it is not retained. Pass a zero-initialized
// or freed output. Returns false without changing it on error. PCM includes
// encoded frame padding (no Xing/LAME gapless trimming). The caller may pass
// its remaining mixer budget to avoid allocating clips that won't fit.
extern "C" bool rr3_mp3_decode_memory(const void* data, std::size_t size,
                                      Rr3Mp3Pcm* out,
                                      std::size_t pcm_budget = RR3_MP3_MAX_PCM_BYTES);
extern "C" void rr3_mp3_free(Rr3Mp3Pcm* pcm);

// On-demand streaming MP3 decoder. Holds only the compressed MP3 bytes plus a
// compact seek index (~1 KB/min) and decodes single 576/1152-sample frames on
// demand during mixing. Eliminates multi-second main-thread load freezes and
// 32 MB PCM pool exhaustion on race music tracks.
extern "C" Rr3Mp3Stream* rr3_mp3_stream_open(const void* data, std::size_t size,
                                             std::uint32_t* out_frames,
                                             std::uint32_t* out_sample_rate,
                                             std::uint32_t* out_channels);
extern "C" bool rr3_mp3_stream_sample(Rr3Mp3Stream* stream,
                                      std::uint32_t frame_index,
                                      std::int16_t* out_left,
                                      std::int16_t* out_right);
extern "C" std::size_t rr3_mp3_stream_bytes(const Rr3Mp3Stream* stream);
extern "C" void rr3_mp3_stream_close(Rr3Mp3Stream* stream);
