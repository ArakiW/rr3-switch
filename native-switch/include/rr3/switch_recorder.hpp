#pragma once

#include "rr3/switch_platform.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace rr3 {
namespace recorder {

// Allowed custom SD-card recording durations (seconds; 0 = unlimited manual).
inline constexpr int kRecordDurationPresets[5] = {60, 180, 300, 600, 0};

inline int normalizeRecordDurationSec(int raw) {
    if (raw <= 0) {
        return 0;  // Unlimited / manual stop
    }
    int best = kRecordDurationPresets[0];
    int bestDist = raw - best;
    if (bestDist < 0) bestDist = -bestDist;
    for (int i = 1; i < 4; ++i) {
        int d = raw - kRecordDurationPresets[i];
        if (d < 0) d = -d;
        if (d < bestDist) {
            bestDist = d;
            best = kRecordDurationPresets[i];
        }
    }
    return best;
}

inline int stepRecordDurationSec(int current, int dir) {
    const int norm = normalizeRecordDurationSec(current);
    int idx = 1;  // default 180s (3 min)
    for (int i = 0; i < 5; ++i) {
        if (kRecordDurationPresets[i] == norm) {
            idx = i;
            break;
        }
    }
    idx = (idx + dir + 5) % 5;
    return kRecordDurationPresets[idx];
}

inline const char* recordDurationLabel(int sec, platform::OverlayLanguage lang) {
    switch (normalizeRecordDurationSec(sec)) {
        case 60:
            switch (lang) {
                case platform::OverlayLanguage::ZhHant: return "1 分鐘";
                case platform::OverlayLanguage::En: return "1 MIN";
                case platform::OverlayLanguage::Ja: return "1 分";
                case platform::OverlayLanguage::ZhHans:
                default: return "1 分钟";
            }
        case 180:
            switch (lang) {
                case platform::OverlayLanguage::ZhHant: return "3 分鐘";
                case platform::OverlayLanguage::En: return "3 MIN";
                case platform::OverlayLanguage::Ja: return "3 分";
                case platform::OverlayLanguage::ZhHans:
                default: return "3 分钟";
            }
        case 300:
            switch (lang) {
                case platform::OverlayLanguage::ZhHant: return "5 分鐘";
                case platform::OverlayLanguage::En: return "5 MIN";
                case platform::OverlayLanguage::Ja: return "5 分";
                case platform::OverlayLanguage::ZhHans:
                default: return "5 分钟";
            }
        case 600:
            switch (lang) {
                case platform::OverlayLanguage::ZhHant: return "10 分鐘";
                case platform::OverlayLanguage::En: return "10 MIN";
                case platform::OverlayLanguage::Ja: return "10 分";
                case platform::OverlayLanguage::ZhHans:
                default: return "10 分钟";
            }
        case 0:
        default:
            switch (lang) {
                case platform::OverlayLanguage::ZhHant: return "不限時 (手動停)";
                case platform::OverlayLanguage::En: return "UNLIMITED";
                case platform::OverlayLanguage::Ja: return "無制限 (手動停止)";
                case platform::OverlayLanguage::ZhHans:
                default: return "不限时 (手动停)";
            }
    }
}

inline const char* recordDurationLabel(int sec, bool zh) {
    return recordDurationLabel(
        sec, zh ? platform::OverlayLanguage::ZhHans
                : platform::OverlayLanguage::En);
}

struct NalSlice {
    const uint8_t* data{nullptr};
    size_t size{0};
    uint8_t nalType{0};
};

// Parses H.264 Annex-B byte streams (00 00 01 or 00 00 00 01 start codes).
// If no start code is found in a non-empty buffer, emits the whole buffer as a
// single NAL unit so raw NAL payloads degrade gracefully.
inline std::vector<NalSlice> parseAnnexBNals(const uint8_t* data, size_t len) {
    std::vector<NalSlice> out;
    if (data == nullptr || len == 0) {
        return out;
    }

    auto findStartCode = [&](size_t pos, size_t* scLen) -> size_t {
        for (size_t i = pos; i + 2 < len; ++i) {
            if (data[i] == 0x00 && data[i + 1] == 0x00) {
                if (data[i + 2] == 0x01) {
                    *scLen = 3;
                    return i;
                }
                if (i + 3 < len && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
                    *scLen = 4;
                    return i;
                }
            }
        }
        return len;
    };

    size_t scLen = 0;
    size_t scPos = findStartCode(0, &scLen);
    if (scPos == len) {
        size_t end = len;
        while (end > 0 && data[end - 1] == 0x00) --end;
        if (end > 0) {
            out.push_back(NalSlice{data, end, static_cast<uint8_t>(data[0] & 0x1Fu)});
        }
        return out;
    }

    while (scPos < len) {
        const size_t nalStart = scPos + scLen;
        size_t nextScLen = 0;
        const size_t nextScPos = findStartCode(nalStart, &nextScLen);
        size_t nalEnd = nextScPos;
        while (nalEnd > nalStart && data[nalEnd - 1] == 0x00) {
            --nalEnd;
        }
        if (nalEnd > nalStart) {
            out.push_back(NalSlice{
                data + nalStart,
                nalEnd - nalStart,
                static_cast<uint8_t>(data[nalStart] & 0x1Fu),
            });
        }
        scPos = nextScPos;
        scLen = nextScLen;
    }
    return out;
}

// Builds ISO/IEC 14496-15 AVCDecoderConfigurationRecord (avcC) from raw SPS/PPS
// NAL units (without Annex-B start codes).
inline std::vector<uint8_t> buildAvcC(const uint8_t* sps, size_t spsLen,
                                      const uint8_t* pps, size_t ppsLen) {
    std::vector<uint8_t> avcc;
    if (sps == nullptr || spsLen < 4 || pps == nullptr || ppsLen == 0 ||
        spsLen > 0xFFFFu || ppsLen > 0xFFFFu) {
        return avcc;
    }
    avcc.reserve(11 + spsLen + ppsLen);
    avcc.push_back(0x01);    // configurationVersion
    avcc.push_back(sps[1]);  // AVCProfileIndication
    avcc.push_back(sps[2]);  // profile_compatibility
    avcc.push_back(sps[3]);  // AVCLevelIndication
    avcc.push_back(0xFF);    // 6 reserved 1-bits + lengthSizeMinusOne=3 (4-byte NAL len)
    avcc.push_back(0xE1);    // 3 reserved 1-bits + numOfSequenceParameterSets=1
    avcc.push_back(static_cast<uint8_t>((spsLen >> 8) & 0xFFu));
    avcc.push_back(static_cast<uint8_t>(spsLen & 0xFFu));
    avcc.insert(avcc.end(), sps, sps + spsLen);
    avcc.push_back(0x01);    // numOfPictureParameterSets=1
    avcc.push_back(static_cast<uint8_t>((ppsLen >> 8) & 0xFFu));
    avcc.push_back(static_cast<uint8_t>(ppsLen & 0xFFu));
    avcc.insert(avcc.end(), pps, pps + ppsLen);
    return avcc;
}

// Auto-calibrates grc:d raw timestamp units from consecutive 48kHz stereo
// 16-bit PCM packets (192 bytes/ms). Returns ticks-per-millisecond divisor
// (1000 = microseconds, 1000000 = nanoseconds, 19200 = 19.2 MHz ticks).
inline uint64_t detectTimestampDivisorToMs(uint64_t deltaRaw,
                                           size_t prevAudioBytes) {
    if (deltaRaw == 0 || prevAudioBytes < 384) {
        return 1000ULL;  // Horizon OS grc:d default: microseconds
    }
    // expectedMs = prevAudioBytes / 192.0  =>  ticksPerMs = deltaRaw * 192 / prevAudioBytes
    const double ticksPerMs =
        (static_cast<double>(deltaRaw) * 192.0) / static_cast<double>(prevAudioBytes);
    if (ticksPerMs >= 500000.0 && ticksPerMs <= 2000000.0) {
        return 1000000ULL;  // nanoseconds
    }
    if (ticksPerMs >= 10000.0 && ticksPerMs <= 40000.0) {
        return 19200ULL;  // 19.2 MHz system ticks
    }
    if (ticksPerMs >= 400.0 && ticksPerMs <= 2500.0) {
        return 1000ULL;  // microseconds
    }
    return 1000ULL;
}

// ---------------------------------------------------------------------------
// Crash-safe streaming Matroska (.mkv) muxer
//   Track 1: V_MPEG4/ISO/AVC  (1280x720 @ 30fps, 4-byte AVCC NAL framing)
//   Track 2: A_PCM/INT/LIT    (48000 Hz, 2ch, 16-bit signed LE PCM)
//
// Uses unknown-size Segment & Clusters so every flushed Cluster on SD card is
// immediately playable in VLC, MPV, PotPlayer, FFmpeg, Windows, and Android
// even if the console powers off mid-recording.
// ---------------------------------------------------------------------------
class MkvStreamMuxer {
public:
    MkvStreamMuxer() = default;
    ~MkvStreamMuxer() { close(); }

    MkvStreamMuxer(const MkvStreamMuxer&) = delete;
    MkvStreamMuxer& operator=(const MkvStreamMuxer&) = delete;

    bool open(const char* path, int width = 1280, int height = 720,
              int fps = 30, int sampleRate = 48000, int channels = 2) {
        close();
        if (path == nullptr || path[0] == '\0') {
            return false;
        }
        fp_ = std::fopen(path, "wb");
        if (fp_ == nullptr) {
            return false;
        }
        ioBuf_.assign(65536u, 0);
        std::setvbuf(fp_, reinterpret_cast<char*>(ioBuf_.data()), _IOFBF,
                     ioBuf_.size());
        width_ = width;
        height_ = height;
        fps_ = fps > 0 ? fps : 30;
        sampleRate_ = sampleRate > 0 ? sampleRate : 48000;
        channels_ = channels > 0 ? channels : 2;
        headerWritten_ = false;
        started_ = false;
        clusterOpen_ = false;
        basePtsMs_ = 0;
        clusterBaseMs_ = 0;
        lastPtsMs_ = 0;
        bytesWritten_ = 0;
        videoFrames_ = 0;
        audioChunks_ = 0;
        if (!sps_.empty() && !pps_.empty()) {
            writeContainerHeader();
        }
        return true;
    }

    void close() {
        if (fp_ != nullptr) {
            std::fflush(fp_);
            std::fclose(fp_);
            fp_ = nullptr;
        }
        headerWritten_ = false;
        started_ = false;
        clusterOpen_ = false;
    }

    void setCodecConfig(const uint8_t* sps, size_t spsLen,
                        const uint8_t* pps, size_t ppsLen) {
        if (sps != nullptr && spsLen >= 4) {
            sps_.assign(sps, sps + spsLen);
        }
        if (pps != nullptr && ppsLen >= 1) {
            pps_.assign(pps, pps + ppsLen);
        }
        if (fp_ != nullptr && !headerWritten_ && !sps_.empty() && !pps_.empty()) {
            writeContainerHeader();
        }
    }

    bool hasCodecConfig() const { return !sps_.empty() && !pps_.empty(); }
    bool isOpen() const { return fp_ != nullptr; }
    bool hasStarted() const { return started_; }
    uint64_t bytesWritten() const { return bytesWritten_; }
    uint64_t videoFrames() const { return videoFrames_; }
    uint64_t audioChunks() const { return audioChunks_; }
    uint64_t elapsedMs() const {
        return (started_ && lastPtsMs_ >= basePtsMs_) ? (lastPtsMs_ - basePtsMs_) : 0;
    }

    bool writeVideoFrame(const uint8_t* annexB, size_t len, uint64_t ptsMs) {
        if (fp_ == nullptr || annexB == nullptr || len == 0) {
            return false;
        }
        const std::vector<NalSlice> nals = parseAnnexBNals(annexB, len);
        if (nals.empty()) {
            return false;
        }

        bool isKeyframe = false;
        avccScratch_.clear();
        for (const NalSlice& nal : nals) {
            if (nal.nalType == 7) {
                if (nal.size >= 4) {
                    sps_.assign(nal.data, nal.data + nal.size);
                }
                continue;
            }
            if (nal.nalType == 8) {
                if (nal.size >= 1) {
                    pps_.assign(nal.data, nal.data + nal.size);
                }
                continue;
            }
            if (nal.nalType == 9) {
                // Access Unit Delimiter — omitted in AVCC framing.
                continue;
            }
            if (nal.nalType == 5) {
                isKeyframe = true;
            }
            const uint32_t nsz = static_cast<uint32_t>(nal.size);
            avccScratch_.push_back(static_cast<uint8_t>((nsz >> 24) & 0xFFu));
            avccScratch_.push_back(static_cast<uint8_t>((nsz >> 16) & 0xFFu));
            avccScratch_.push_back(static_cast<uint8_t>((nsz >> 8) & 0xFFu));
            avccScratch_.push_back(static_cast<uint8_t>(nsz & 0xFFu));
            avccScratch_.insert(avccScratch_.end(), nal.data, nal.data + nal.size);
        }

        if (!headerWritten_ && !sps_.empty() && !pps_.empty()) {
            if (!writeContainerHeader()) {
                return false;
            }
        }
        if (!headerWritten_ || avccScratch_.empty()) {
            return true;
        }

        if (!started_) {
            if (!isKeyframe) {
                // Wait for the first IDR keyframe so playback starts cleanly.
                return true;
            }
            started_ = true;
            basePtsMs_ = ptsMs;
            lastPtsMs_ = ptsMs;
        }

        const uint64_t relStreamMs =
            (ptsMs >= basePtsMs_) ? (ptsMs - basePtsMs_) : 0;
        if (ptsMs > lastPtsMs_) {
            lastPtsMs_ = ptsMs;
        }

        const bool needCluster =
            !clusterOpen_ ||
            relStreamMs < clusterBaseMs_ ||
            (relStreamMs - clusterBaseMs_) >= 20000ULL ||
            (isKeyframe && (relStreamMs - clusterBaseMs_) >= 500ULL);
        if (needCluster) {
            if (clusterOpen_) {
                std::fflush(fp_);
            }
            if (!beginCluster(relStreamMs)) {
                return false;
            }
        }

        const int64_t relBlock =
            static_cast<int64_t>(relStreamMs) - static_cast<int64_t>(clusterBaseMs_);
        if (!writeSimpleBlock(1u, relBlock, isKeyframe ? 0x80u : 0x00u,
                              avccScratch_.data(), avccScratch_.size())) {
            return false;
        }
        ++videoFrames_;
        return true;
    }

    bool writeAudioChunk(const uint8_t* pcm16Le, size_t len, uint64_t ptsMs) {
        if (fp_ == nullptr || pcm16Le == nullptr || len == 0 || !started_) {
            return false;
        }
        const uint64_t relStreamMs =
            (ptsMs >= basePtsMs_) ? (ptsMs - basePtsMs_) : 0;
        if (ptsMs > lastPtsMs_) {
            lastPtsMs_ = ptsMs;
        }

        if (!clusterOpen_ || relStreamMs < clusterBaseMs_ ||
            (relStreamMs - clusterBaseMs_) >= 20000ULL) {
            if (clusterOpen_) {
                std::fflush(fp_);
            }
            if (!beginCluster(relStreamMs)) {
                return false;
            }
        }

        const int64_t relBlock =
            static_cast<int64_t>(relStreamMs) - static_cast<int64_t>(clusterBaseMs_);
        if (!writeSimpleBlock(2u, relBlock, 0x80u, pcm16Le, len)) {
            return false;
        }
        ++audioChunks_;
        return true;
    }

private:
    static void appendId(std::vector<uint8_t>& out, uint32_t id) {
        if (id > 0xFFFFFFu) out.push_back(static_cast<uint8_t>((id >> 24) & 0xFFu));
        if (id > 0xFFFFu) out.push_back(static_cast<uint8_t>((id >> 16) & 0xFFu));
        if (id > 0xFFu) out.push_back(static_cast<uint8_t>((id >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>(id & 0xFFu));
    }

    static void appendVintSize(std::vector<uint8_t>& out, uint64_t sz) {
        if (sz < 0x7Fu) {
            out.push_back(static_cast<uint8_t>(0x80u | sz));
        } else if (sz < 0x3FFFu) {
            out.push_back(static_cast<uint8_t>(0x40u | ((sz >> 8) & 0x3Fu)));
            out.push_back(static_cast<uint8_t>(sz & 0xFFu));
        } else if (sz < 0x1FFFFFu) {
            out.push_back(static_cast<uint8_t>(0x20u | ((sz >> 16) & 0x1Fu)));
            out.push_back(static_cast<uint8_t>((sz >> 8) & 0xFFu));
            out.push_back(static_cast<uint8_t>(sz & 0xFFu));
        } else {
            out.push_back(static_cast<uint8_t>(0x10u | ((sz >> 24) & 0x0Fu)));
            out.push_back(static_cast<uint8_t>((sz >> 16) & 0xFFu));
            out.push_back(static_cast<uint8_t>((sz >> 8) & 0xFFu));
            out.push_back(static_cast<uint8_t>(sz & 0xFFu));
        }
    }

    static void appendUnknownSize(std::vector<uint8_t>& out) {
        static constexpr uint8_t kUnknown8[8] = {
            0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        out.insert(out.end(), kUnknown8, kUnknown8 + 8);
    }

    static void appendUint(std::vector<uint8_t>& out, uint32_t id, uint64_t val) {
        uint8_t tmp[8]{};
        size_t n = 0;
        do {
            tmp[7 - n] = static_cast<uint8_t>(val & 0xFFu);
            val >>= 8;
            ++n;
        } while (val != 0 && n < 8);
        appendId(out, id);
        appendVintSize(out, n);
        out.insert(out.end(), tmp + (8 - n), tmp + 8);
    }

    static void appendFloat64(std::vector<uint8_t>& out, uint32_t id, double val) {
        uint64_t bits = 0;
        static_assert(sizeof(double) == sizeof(uint64_t), "double must be 64-bit");
        std::memcpy(&bits, &val, sizeof(bits));
        appendId(out, id);
        appendVintSize(out, 8);
        for (int s = 56; s >= 0; s -= 8) {
            out.push_back(static_cast<uint8_t>((bits >> s) & 0xFFu));
        }
    }

    static void appendString(std::vector<uint8_t>& out, uint32_t id, const char* s) {
        const size_t n = std::strlen(s);
        appendId(out, id);
        appendVintSize(out, n);
        out.insert(out.end(), reinterpret_cast<const uint8_t*>(s),
                   reinterpret_cast<const uint8_t*>(s) + n);
    }

    static void appendBinary(std::vector<uint8_t>& out, uint32_t id,
                             const uint8_t* data, size_t n) {
        appendId(out, id);
        appendVintSize(out, n);
        out.insert(out.end(), data, data + n);
    }

    static void appendMaster(std::vector<uint8_t>& out, uint32_t id,
                             const std::vector<uint8_t>& body) {
        appendId(out, id);
        appendVintSize(out, body.size());
        out.insert(out.end(), body.begin(), body.end());
    }

    bool writeRaw(const uint8_t* data, size_t len) {
        if (fp_ == nullptr || len == 0) {
            return true;
        }
        const size_t written = std::fwrite(data, 1, len, fp_);
        bytesWritten_ += written;
        return written == len;
    }

    bool writeContainerHeader() {
        const std::vector<uint8_t> avcc =
            buildAvcC(sps_.data(), sps_.size(), pps_.data(), pps_.size());
        if (avcc.empty()) {
            return false;
        }

        std::vector<uint8_t> buf;
        buf.reserve(512);

        // EBML Header (0x1A45DFA3)
        std::vector<uint8_t> ebml;
        appendUint(ebml, 0x4286u, 1);  // EBMLVersion
        appendUint(ebml, 0x42F7u, 1);  // EBMLReadVersion
        appendUint(ebml, 0x42F2u, 4);  // EBMLMaxIDLength
        appendUint(ebml, 0x42F3u, 8);  // EBMLMaxSizeLength
        appendString(ebml, 0x4282u, "matroska");
        appendUint(ebml, 0x4287u, 4);  // DocTypeVersion
        appendUint(ebml, 0x4285u, 2);  // DocTypeReadVersion
        appendMaster(buf, 0x1A45DFA3u, ebml);

        // Segment (0x18538067) with unknown size for streaming & crash safety
        appendId(buf, 0x18538067u);
        appendUnknownSize(buf);

        // Info (0x1549A966)
        std::vector<uint8_t> info;
        appendUint(info, 0x2AD7B1u, 1000000ULL);  // TimestampScale = 1 ms
        appendString(info, 0x4D80u, "rr3-switch");
        appendString(info, 0x5741u, "rr3-switch-grcd");
        appendMaster(buf, 0x1549A966u, info);

        // Tracks (0x1654AE6B)
        std::vector<uint8_t> tracks;

        // Track 1: H.264 Video
        {
            std::vector<uint8_t> vinfo;
            appendUint(vinfo, 0xB0u, static_cast<uint64_t>(width_));
            appendUint(vinfo, 0xBAu, static_cast<uint64_t>(height_));

            std::vector<uint8_t> te;
            appendUint(te, 0xD7u, 1);    // TrackNumber
            appendUint(te, 0x73C5u, 1);  // TrackUID
            appendUint(te, 0x83u, 1);    // TrackType = video
            appendUint(te, 0x9Cu, 0);    // FlagLacing = 0
            appendUint(te, 0x23E383u,
                       1000000000ULL / static_cast<uint64_t>(fps_));
            appendString(te, 0x86u, "V_MPEG4/ISO/AVC");
            appendBinary(te, 0x63A2u, avcc.data(), avcc.size());
            appendMaster(te, 0xE0u, vinfo);
            appendMaster(tracks, 0xAEu, te);
        }

        // Track 2: Uncompressed 48kHz 16-bit LE Stereo PCM Audio
        {
            std::vector<uint8_t> ainfo;
            appendFloat64(ainfo, 0xB5u, static_cast<double>(sampleRate_));
            appendUint(ainfo, 0x9Fu, static_cast<uint64_t>(channels_));
            appendUint(ainfo, 0x6264u, 16);  // BitDepth

            std::vector<uint8_t> te;
            appendUint(te, 0xD7u, 2);    // TrackNumber
            appendUint(te, 0x73C5u, 2);  // TrackUID
            appendUint(te, 0x83u, 2);    // TrackType = audio
            appendUint(te, 0x9Cu, 0);    // FlagLacing = 0
            appendString(te, 0x86u, "A_PCM/INT/LIT");
            appendMaster(te, 0xE1u, ainfo);
            appendMaster(tracks, 0xAEu, te);
        }

        appendMaster(buf, 0x1654AE6Bu, tracks);

        if (!writeRaw(buf.data(), buf.size())) {
            return false;
        }
        std::fflush(fp_);
        headerWritten_ = true;
        return true;
    }

    bool beginCluster(uint64_t clusterMs) {
        std::vector<uint8_t> hdr;
        hdr.reserve(32);
        appendId(hdr, 0x1F43B675u);  // Cluster
        appendUnknownSize(hdr);
        appendUint(hdr, 0xE7u, clusterMs);  // Cluster Timestamp
        if (!writeRaw(hdr.data(), hdr.size())) {
            return false;
        }
        clusterBaseMs_ = clusterMs;
        clusterOpen_ = true;
        return true;
    }

    bool writeSimpleBlock(uint8_t trackNum, int64_t relMs, uint8_t flags,
                          const uint8_t* payload, size_t payloadLen) {
        if (relMs < -32768) relMs = -32768;
        if (relMs > 32767) relMs = 32767;
        const int16_t rel16 = static_cast<int16_t>(relMs);

        std::vector<uint8_t> hdr;
        hdr.reserve(16);
        appendId(hdr, 0xA3u);  // SimpleBlock
        appendVintSize(hdr, 4u + payloadLen);
        hdr.push_back(static_cast<uint8_t>(0x80u | (trackNum & 0x7Fu)));
        hdr.push_back(static_cast<uint8_t>((static_cast<uint16_t>(rel16) >> 8) & 0xFFu));
        hdr.push_back(static_cast<uint8_t>(static_cast<uint16_t>(rel16) & 0xFFu));
        hdr.push_back(flags);

        return writeRaw(hdr.data(), hdr.size()) && writeRaw(payload, payloadLen);
    }

    std::FILE* fp_{nullptr};
    std::vector<uint8_t> ioBuf_;
    std::vector<uint8_t> sps_;
    std::vector<uint8_t> pps_;
    std::vector<uint8_t> avccScratch_;
    int width_{1280};
    int height_{720};
    int fps_{30};
    int sampleRate_{48000};
    int channels_{2};
    bool headerWritten_{false};
    bool started_{false};
    bool clusterOpen_{false};
    uint64_t basePtsMs_{0};
    uint64_t clusterBaseMs_{0};
    uint64_t lastPtsMs_{0};
    uint64_t bytesWritten_{0};
    uint64_t videoFrames_{0};
    uint64_t audioChunks_{0};
};

}  // namespace recorder

struct SwitchRecordingStatus {
    bool nativeSupported{false};
    bool nativeInitialized{false};
    bool nativeEnabled{false};
    bool grcdAvailable{false};
    bool sdActive{false};
    bool sdWaitingKeyframe{false};
    int elapsedSec{0};
    int maxDurationSec{0};
    uint64_t bytesWritten{0};
    uint64_t videoFrames{0};
    char lastFileName[96]{};
    char lastError[128]{};
};

// Runtime Switch recording API (native 30s Album + grc:d custom-duration SD MKV).
void initSwitchRecording(bool enableNative30s);
void setNative30sRecordingEnabled(bool enabled);
bool startCustomSdRecording(int maxDurationSec, char* outStatus, size_t outCap,
                            platform::OverlayLanguage lang);
bool startCustomSdRecording(int maxDurationSec, char* outStatus, size_t outCap,
                            bool zh);
bool stopCustomSdRecording(char* outStatus, size_t outCap,
                           platform::OverlayLanguage lang);
bool stopCustomSdRecording(char* outStatus, size_t outCap, bool zh);
// Polled from main render loop; returns true when a timed recording just
// auto-completed (filling outToast with a user-facing completion message).
bool serviceSwitchRecordingOnFrame(unsigned long long frame, char* outToast,
                                   size_t outToastCap,
                                   platform::OverlayLanguage lang);
bool serviceSwitchRecordingOnFrame(unsigned long long frame, char* outToast,
                                   size_t outToastCap, bool zh);
void shutdownSwitchRecording();
SwitchRecordingStatus getSwitchRecordingStatus();

}  // namespace rr3
