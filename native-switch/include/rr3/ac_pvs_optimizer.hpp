#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rr3 {
namespace ac_pvs {

struct AcPvsOptStats {
    bool rebuilt{false};
    uint32_t meshCount{0};
    uint32_t origCells{0};
    uint32_t newCells{0};
    uint32_t origEntries{0};
    uint32_t newEntries{0};
    uint32_t origBytes{0};
    uint32_t newBytes{0};
    float origCellSize{0.0f};
    float newCellSize{0.0f};
    float origMaskBitsAvg{0.0f};
    float newMaskBitsAvg{0.0f};
    float origPctScGe48{0.0f};
    float newPctScGe48{0.0f};
};

// Rebuilds an over-permissive AC track .pvs v2 file in-memory using exact
// 16-sector directional visibility masks and calibrated screen-coverage scores
// derived from the companion processed/high/hatch.m3g geometry.
//
// Returns true and fills `outPvs` when a rebuild was needed and succeeded.
// Returns false (leaving `outPvs` untouched) when the input PVS is already
// well-culled or when the inputs fail validation.
bool optimizeAcTrackPvsBytes(const uint8_t* m3gData, size_t m3gSize,
                             const uint8_t* origPvsData, size_t origPvsSize,
                             std::vector<uint8_t>& outPvs,
                             AcPvsOptStats* statsOut = nullptr);

// Unconditionally builds an optimized AC track .pvs v2 file directly from
// processed/high/hatch.m3g geometry (used for offline pre-baking and tests).
bool buildAcTrackPvsBytes(const uint8_t* m3gData, size_t m3gSize,
                          std::vector<uint8_t>& outPvs,
                          AcPvsOptStats* statsOut = nullptr);

}  // namespace ac_pvs
}  // namespace rr3
