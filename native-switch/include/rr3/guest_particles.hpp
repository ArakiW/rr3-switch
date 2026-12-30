#pragma once

#include "rr3/switch_platform.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rr3 {
namespace particles {

// Exact RR3 string hash (libRealRacing3.so @ 0xD34EA0):
//   h = (int8_t)s[0] << 7;
//   for (c : s) h = (h * 1000003u) ^ (uint32_t)(int32_t)(int8_t)c;
//   h ^= (uint32_t)len;
uint32_t hashParticleKey(const char* key);

// Decoded property hashes in RR3's particles/particles.bin (version 1).
constexpr uint32_t kHashName = 0x4E06CBC5U;
constexpr uint32_t kHashAppearance = 0xBAC6B8CCU;
constexpr uint32_t kHashSpawnRateMin = 0xFDF51185U;
constexpr uint32_t kHashSpawnRateMax = 0xFE6F238BU;
constexpr uint32_t kHashLifeMin = 0xED015543U;
constexpr uint32_t kHashLifeMax = 0xED7B674DU;
constexpr uint32_t kHashScaleStartMin = 0xD782E739U;
constexpr uint32_t kHashScaleStartMax = 0xD708D537U;
constexpr uint32_t kHashScaleEndMin = 0xC6839804U;
constexpr uint32_t kHashScaleEndMax = 0xC609863AU;
constexpr uint32_t kHashScaleExponent = 0xC047D292U;
constexpr uint32_t kHashAlphaStartMin = 0x0AF58E67U;
constexpr uint32_t kHashAlphaStartMax = 0x0B6FA069U;
constexpr uint32_t kHashAlphaExponent = 0xB17D36B8U;
constexpr uint32_t kHashMagnetismStart = 0x33077309U;
constexpr uint32_t kHashMagnetismEnd = 0x8DA022E0U;
constexpr uint32_t kHashMagnetismEndTime = 0x2CC82679U;
// Decoded appearance property hashes in RR3's particles/particles.bin:
constexpr uint32_t kHashColourMin = 0x50FC3233U;
constexpr uint32_t kHashColourMax = 0x5082204DU;

enum class ParticleEnvMode : uint8_t {
    DryTarmac = 0,   // Crisp white/light-grey dry motorsport tire smoke
    WetRain = 1,     // Cool translucent silver-blue wet rain mist / rooster-tail spray
    RallyGravel = 2, // Billowing warm tan-grey rally gravel dust plumes
    RallyDirt = 3,   // Dense earthy ochre-brown off-road / dirt rally plumes
};

struct PatchStats {
    uint32_t emittersTotal{0};
    uint32_t emittersModified{0};
    uint32_t appearancesTotal{0};
    uint32_t appearancesModified{0};
};

// Transforms a stock RR3 particles/particles.bin buffer for the requested
// SmokeLevel and ParticleEnvMode. When level == SmokeLevel::Original and
// envMode == ParticleEnvMode::DryTarmac, copies input verbatim after validating
// header structure. Returns false only if input is malformed.
bool buildEnhancedParticlesBin(const uint8_t* input, size_t inputSize,
                               platform::SmokeLevel level,
                               std::vector<uint8_t>& output,
                               PatchStats* statsOut = nullptr,
                               ParticleEnvMode envMode = ParticleEnvMode::DryTarmac);

}  // namespace particles
}  // namespace rr3
