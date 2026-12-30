#include "rr3/ac_pvs_optimizer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>
#include <zlib.h>

namespace rr3 {
namespace ac_pvs {
namespace {

constexpr uint32_t kPvsMagic = 0x0FF1C1A1u;
constexpr uint32_t kPvsVersion = 2u;
constexpr uint32_t kMaxGridCells = 900u;
constexpr uint32_t kMaxPvsBytes = 1800000u;
constexpr uint32_t kMaxEntriesPerCell = 260u;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 2.0f * kPi;
constexpr float kRadToDeg = 180.0f / kPi;

inline uint16_t readU16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline int16_t readI16(const uint8_t* p) {
    int16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t readU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline int32_t readI32(const uint8_t* p) {
    int32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline float readF32(const uint8_t* p) {
    float v = 0.0f;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void appendU16(std::vector<uint8_t>& buf, uint16_t v) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), b, b + sizeof(v));
}

inline void appendU32(std::vector<uint8_t>& buf, uint32_t v) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), b, b + sizeof(v));
}

inline void appendI32(std::vector<uint8_t>& buf, int32_t v) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), b, b + sizeof(v));
}

inline void appendF32(std::vector<uint8_t>& buf, float v) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), b, b + sizeof(v));
}

inline int popcount16(uint16_t x) {
    int c = 0;
    while (x != 0u) {
        x &= static_cast<uint16_t>(x - 1u);
        ++c;
    }
    return c;
}

inline bool skipObject3DPrefix(const uint8_t* data, size_t len, size_t& pos,
                               int32_t* outMatIdx = nullptr) {
    // userID(4) + animTracksCount(4)
    if (pos + 8 > len) return false;
    pos += 4;
    const uint32_t nat = readU32(data + pos);
    pos += 4;
    if (nat > (len - pos) / 4u) return false;
    pos += static_cast<size_t>(nat) * 4u;
    if (pos + 4 > len) return false;
    const uint32_t nup = readU32(data + pos);
    pos += 4;
    for (uint32_t i = 0; i < nup; ++i) {
        if (pos + 8 > len) return false;
        const uint32_t pid = readU32(data + pos);
        const uint32_t vlen = readU32(data + pos + 4);
        pos += 8;
        if (vlen > len - pos) return false;
        if (outMatIdx != nullptr && pid == 5u && vlen == 4u) {
            *outMatIdx = readI32(data + pos);
        }
        pos += vlen;
    }
    return true;
}

struct M3gObjectSpan {
    uint8_t type{0};
    uint32_t secIdx{0};
    uint32_t offset{0};
    uint32_t length{0};
};

struct MeshBox {
    float x0{0.0f};
    float x1{0.0f};
    float y0{0.0f};
    float y1{0.0f};
    float z0{0.0f};  // PVS space: pz = -m3g_z
    float z1{0.0f};
    float cx{0.0f};
    float cz{0.0f};
    float hx{0.0f};
    float hy{0.0f};  // full 3D vertical span (maxY - minY)
    float hz{0.0f};
    float rad{0.0f};
    int32_t matIdx{-1};
    bool isAlpha{false};
    bool valid{false};
};

struct PvsEntry {
    uint32_t meshId{0};
    uint16_t mask{0};
    uint16_t score{0};
};

inline float wrapPi(float rad) {
    if (rad > kPi) rad -= kTwoPi;
    if (rad < -kPi) rad += kTwoPi;
    return rad;
}

inline int radToSector16(float rad) {
    // Verified against libRealRacing3.so PVS::SetCamera (0x1333200..0x13333f8):
    // sector = floor(((atan2(-dx_pvs, dz_pvs) * 180 / pi) mod 360) / 22.5) & 15
    float deg = rad * kRadToDeg;
    if (deg < 0.0f) deg += 360.0f;
    if (deg >= 360.0f) deg -= 360.0f;
    if (deg < 0.0f) deg = 0.0f;
    int s = static_cast<int>(std::floor(deg / 22.5f));
    return s & 15;
}

uint16_t computeDirectionalMask(float cMinX, float cMaxX, float cMinZ, float cMaxZ,
                                const MeshBox& m, float cellSize) {
    // Exact Minkowski difference box D = { m - c : m in M, c in C }:
    // all camera-to-mesh bearings are strictly bounded by D's 4 corners.
    const float dxMin = m.x0 - cMaxX;
    const float dxMax = m.x1 - cMinX;
    const float dzMin = m.z0 - cMaxZ;
    const float dzMax = m.z1 - cMinZ;

    // Overlapping or touching boxes can appear in any viewing direction.
    if (dxMin <= 0.0f && dxMax >= 0.0f && dzMin <= 0.0f && dzMax >= 0.0f) {
        return 0xFFFFu;
    }

    const float dxBox = (dxMin > 0.0f) ? dxMin : ((dxMax < 0.0f) ? -dxMax : 0.0f);
    const float dzBox = (dzMin > 0.0f) ? dzMin : ((dzMax < 0.0f) ? -dzMax : 0.0f);
    const float nearGuard = std::max(cellSize * 0.65f, 24.0f);
    if (dxBox * dxBox + dzBox * dzBox <= nearGuard * nearGuard) {
        return 0xFFFFu;
    }

    // D is convex and separated from (0,0) by >= 24m, so its angular span is
    // strictly < pi and achieved by its 4 corners (only 4 atan2 calls total).
    const float a0 = std::atan2(-dxMin, dzMin);
    const float d1 = wrapPi(std::atan2(-dxMin, dzMax) - a0);
    const float d2 = wrapPi(std::atan2(-dxMax, dzMin) - a0);
    const float d3 = wrapPi(std::atan2(-dxMax, dzMax) - a0);

    float dMin = 0.0f;
    float dMax = 0.0f;
    if (d1 < dMin) dMin = d1;
    if (d1 > dMax) dMax = d1;
    if (d2 < dMin) dMin = d2;
    if (d2 > dMax) dMax = d2;
    if (d3 < dMin) dMin = d3;
    if (d3 > dMax) dMax = d3;

    const float span = dMax - dMin;
    if (span >= 1.75f * kPi) {
        return 0xFFFFu;
    }

    const int sLo = radToSector16(a0 + dMin);
    const int sHi = radToSector16(a0 + dMax);
    const int arcLen = ((sHi - sLo) & 15) + 1;
    if (arcLen >= 14) {
        return 0xFFFFu;
    }

    // Expand by +/-1 sector (+/-22.5 deg) on each side for conservative zero-pop visibility.
    uint16_t mask = 0u;
    for (int off = -1; off <= arcLen; ++off) {
        const int bit = (sLo + off + 16) & 15;
        mask |= static_cast<uint16_t>(1u << bit);
    }
    return mask;
}

inline float boxDistSq2D(const MeshBox& a, const MeshBox& b) {
    const float dx = std::max(0.0f, std::max(a.x0 - b.x1, b.x0 - a.x1));
    const float dz = std::max(0.0f, std::max(a.z0 - b.z1, b.z0 - a.z1));
    return dx * dx + dz * dz;
}

struct CellCoord {
    int32_t cz{0};
    int32_t cx{0};
};

// Stamps road-corridor anchor boxes onto a grid of spacing `cs` and returns
// unique sorted (cz, cx) cells. Returns false immediately if cell count blows past
// `maxCells` so the caller can step `cs` up without wasting CPU on empty space.
bool stampCorridorCells(const std::vector<MeshBox>& anchors, float cs,
                        uint32_t maxCells, std::vector<CellCoord>& outCells) {
    outCells.clear();
    const float pad = std::min(std::max(cs * 0.75f, 110.0f), 160.0f);
    const float invCs = 1.0f / cs;
    std::vector<CellCoord> raw;
    raw.reserve(std::min<size_t>(static_cast<size_t>(maxCells) * 4u, 8192u));

    for (const MeshBox& b : anchors) {
        const int32_t x0 = static_cast<int32_t>(std::floor((b.x0 - pad) * invCs));
        const int32_t x1 = static_cast<int32_t>(std::floor((b.x1 + pad) * invCs));
        const int32_t z0 = static_cast<int32_t>(std::floor((b.z0 - pad) * invCs));
        const int32_t z1 = static_cast<int32_t>(std::floor((b.z1 + pad) * invCs));
        const int64_t nx = static_cast<int64_t>(x1) - static_cast<int64_t>(x0) + 1;
        const int64_t nz = static_cast<int64_t>(z1) - static_cast<int64_t>(z0) + 1;
        if (nx <= 0 || nz <= 0 || nx > 256 || nz > 256 || nx * nz > 4096) {
            return false;
        }
        for (int32_t cz = z0; cz <= z1; ++cz) {
            for (int32_t cx = x0; cx <= x1; ++cx) {
                raw.push_back(CellCoord{cz, cx});
            }
        }
        if (raw.size() > static_cast<size_t>(maxCells) * 32u) {
            std::sort(raw.begin(), raw.end(), [](const CellCoord& a, const CellCoord& b) {
                return (a.cz != b.cz) ? (a.cz < b.cz) : (a.cx < b.cx);
            });
            raw.erase(std::unique(raw.begin(), raw.end(),
                                  [](const CellCoord& a, const CellCoord& b) {
                                      return a.cz == b.cz && a.cx == b.cx;
                                  }),
                      raw.end());
            if (raw.size() > maxCells) {
                return false;
            }
        }
    }

    std::sort(raw.begin(), raw.end(), [](const CellCoord& a, const CellCoord& b) {
        return (a.cz != b.cz) ? (a.cz < b.cz) : (a.cx < b.cx);
    });
    raw.erase(std::unique(raw.begin(), raw.end(),
                          [](const CellCoord& a, const CellCoord& b) {
                              return a.cz == b.cz && a.cx == b.cx;
                          }),
              raw.end());
    if (raw.empty() || raw.size() > maxCells) {
        return false;
    }
    outCells.swap(raw);
    return true;
}

void buildCorridorAnchors(const std::vector<MeshBox>& meshes,
                          std::vector<MeshBox>& outAnchors) {
    outAnchors.clear();
    std::vector<uint32_t> cand;
    cand.reserve(meshes.size());
    for (uint32_t i = 0; i < meshes.size(); ++i) {
        if (meshes[i].valid && meshes[i].matIdx == 0) {
            cand.push_back(i);
        }
    }
    if (cand.size() < 2u) {
        cand.clear();
        for (uint32_t i = 0; i < meshes.size(); ++i) {
            if (meshes[i].valid && meshes[i].rad <= 1200.0f) {
                cand.push_back(i);
            }
        }
    }
    if (cand.empty()) {
        for (uint32_t i = 0; i < meshes.size(); ++i) {
            if (meshes[i].valid) {
                cand.push_back(i);
            }
        }
    }
    if (cand.empty()) {
        return;
    }

    // 1. Reject single giant sky/ocean/horizon meshes when normal-sized road chunks exist.
    std::vector<uint32_t> sizeFiltered;
    sizeFiltered.reserve(cand.size());
    if (cand.size() >= 4u) {
        std::vector<float> rads;
        rads.reserve(cand.size());
        for (uint32_t idx : cand) rads.push_back(meshes[idx].rad);
        std::nth_element(rads.begin(), rads.begin() + rads.size() / 2u, rads.end());
        const float medRad = rads[rads.size() / 2u];
        const float radCap = std::max(medRad * 6.0f, 1600.0f);
        for (uint32_t idx : cand) {
            if (meshes[idx].rad <= radCap) {
                sizeFiltered.push_back(idx);
            }
        }
    }
    if (sizeFiltered.size() < 2u) {
        sizeFiltered = cand;
    }

    // 2. Reject isolated off-map outlier road chunks (box distance > 650m to every other chunk).
    constexpr float kNeighborDistSq = 650.0f * 650.0f;
    if (sizeFiltered.size() >= 4u) {
        for (size_t i = 0; i < sizeFiltered.size(); ++i) {
            const MeshBox& a = meshes[sizeFiltered[i]];
            bool hasNeighbor = false;
            for (size_t j = 0; j < sizeFiltered.size(); ++j) {
                if (i == j) continue;
                if (boxDistSq2D(a, meshes[sizeFiltered[j]]) <= kNeighborDistSq) {
                    hasNeighbor = true;
                    break;
                }
            }
            if (hasNeighbor) {
                outAnchors.push_back(a);
            }
        }
    }
    if (outAnchors.size() < 2u) {
        outAnchors.clear();
        for (uint32_t idx : sizeFiltered) {
            outAnchors.push_back(meshes[idx]);
        }
    }
}

bool parseM3gMeshes(const uint8_t* m3gData, size_t m3gSize,
                    std::vector<MeshBox>& outMeshes) {
    if (m3gData == nullptr || m3gSize < 25) {
        return false;
    }
    // Check M3G 12-byte magic signature (0xAB 'J' 'S' 'R' '1' '8' '4' 0xBB 0x0D 0x0A 0x1A 0x0A)
    static constexpr uint8_t kM3gSig[12] = {
        0xAB, 0x4A, 0x53, 0x52, 0x31, 0x38, 0x34, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
    if (std::memcmp(m3gData, kM3gSig, sizeof(kM3gSig)) != 0) {
        return false;
    }

    std::vector<std::vector<uint8_t>> sections;
    sections.reserve(4);
    std::vector<M3gObjectSpan> objs;
    objs.reserve(2048);
    // 1-based indexing slot 0 unused
    objs.push_back(M3gObjectSpan{});

    size_t pos = 12;
    while (pos < m3gSize) {
        if (pos + 13 > m3gSize) {
            return false;
        }
        const uint8_t scheme = m3gData[pos];
        const uint32_t totalSz = readU32(m3gData + pos + 1);
        const uint32_t uncompSz = readU32(m3gData + pos + 5);
        if (totalSz < 13 || totalSz > m3gSize - pos) {
            return false;
        }
        if (uncompSz > 96u * 1024u * 1024u) {
            return false;
        }
        const uint8_t* payload = m3gData + pos + 9;
        const size_t payloadLen = static_cast<size_t>(totalSz) - 13u;

        std::vector<uint8_t> secBuf;
        if (scheme == 0u) {
            secBuf.assign(payload, payload + payloadLen);
        } else if (scheme == 1u) {
            secBuf.resize(uncompSz);
            uLongf dstLen = static_cast<uLongf>(uncompSz);
            const int zrc = ::uncompress(
                secBuf.data(), &dstLen, payload, static_cast<uLong>(payloadLen));
            if (zrc != Z_OK || dstLen != static_cast<uLongf>(uncompSz)) {
                return false;
            }
        } else {
            return false;
        }

        const uint32_t secIdx = static_cast<uint32_t>(sections.size());
        size_t op = 0;
        const size_t secLen = secBuf.size();
        while (op < secLen) {
            if (op + 5 > secLen) {
                return false;
            }
            const uint8_t ot = secBuf[op];
            const uint32_t olen = readU32(secBuf.data() + op + 1);
            if (olen > secLen - (op + 5)) {
                return false;
            }
            M3gObjectSpan sp{};
            sp.type = ot;
            sp.secIdx = secIdx;
            sp.offset = static_cast<uint32_t>(op + 5);
            sp.length = olen;
            objs.push_back(sp);
            op += 5 + olen;
        }
        sections.push_back(std::move(secBuf));
        pos += totalSz;
    }

    const size_t objCount = objs.size();
    auto getObjPtr = [&](uint32_t oid, uint8_t expectType, size_t& outLen) -> const uint8_t* {
        if (oid == 0 || oid >= objCount) return nullptr;
        const M3gObjectSpan& sp = objs[oid];
        if (sp.type != expectType) return nullptr;
        outLen = sp.length;
        return sections[sp.secIdx].data() + sp.offset;
    };

    outMeshes.clear();
    for (uint32_t oid = 1; oid < objCount; ++oid) {
        if (objs[oid].type != 14u) continue;  // Mesh
        size_t mlen = 0;
        const uint8_t* mb = getObjPtr(oid, 14u, mlen);
        if (mb == nullptr || mlen < 24) continue;

        size_t mp = 0;
        int32_t matIdx = -1;
        if (!skipObject3DPrefix(mb, mlen, mp, &matIdx)) continue;
        if (mlen < mp + 16) continue;

        const uint32_t vbId = readU32(mb + mlen - 16);
        const uint32_t subcnt = readU32(mb + mlen - 12);
        const uint32_t appId = readU32(mb + mlen - 4);
        if (subcnt != 1u) {
            // Unexpected submesh layout; abort safely rather than corrupting IDs.
            return false;
        }

        bool isAlpha = false;
        size_t alen = 0;
        const uint8_t* ab = getObjPtr(appId, 3u, alen);  // Appearance
        if (ab != nullptr) {
            size_t ap = 0;
            if (skipObject3DPrefix(ab, alen, ap) && ap + 5 <= alen) {
                const uint32_t cmId = readU32(ab + ap + 1);
                isAlpha = (cmId != 0u);
            }
        }

        MeshBox box{};
        box.matIdx = matIdx;
        box.isAlpha = isAlpha;

        size_t vblen = 0;
        const uint8_t* vb = getObjPtr(vbId, 21u, vblen);  // VertexBuffer
        if (vb != nullptr) {
            size_t vp = 0;
            if (skipObject3DPrefix(vb, vblen, vp) && vp + 24 <= vblen) {
                const uint32_t posId = readU32(vb + vp + 4);
                const float biasX = readF32(vb + vp + 8);
                const float biasY = readF32(vb + vp + 12);
                const float biasZ = readF32(vb + vp + 16);
                const float scale = readF32(vb + vp + 20);

                size_t valen = 0;
                const uint8_t* va = getObjPtr(posId, 20u, valen);  // VertexArray
                if (va != nullptr) {
                    size_t vap = 0;
                    if (skipObject3DPrefix(va, valen, vap) && vap + 5 <= valen) {
                        const uint8_t cs = va[vap];
                        const uint8_t cc = va[vap + 1];
                        const uint16_t vc = readU16(va + vap + 3);
                        const size_t dataOff = vap + 5;
                        const bool validCs = (cs == 1u || cs == 2u || cs == 4u);
                        if (validCs && cc == 3u && vc > 0u &&
                            static_cast<size_t>(vc) * 3u * cs <= valen - dataOff) {
                            float minX = std::numeric_limits<float>::max();
                            float maxX = std::numeric_limits<float>::lowest();
                            float minY = std::numeric_limits<float>::max();
                            float maxY = std::numeric_limits<float>::lowest();
                            float minZ = std::numeric_limits<float>::max();
                            float maxZ = std::numeric_limits<float>::lowest();
                            const uint8_t* raw = va + dataOff;
                            for (uint32_t vi = 0; vi < vc; ++vi) {
                                float x = 0.0f;
                                float y = 0.0f;
                                float z = 0.0f;
                                const uint8_t* p = raw + static_cast<size_t>(vi) * 3u * cs;
                                if (cs == 4u) {
                                    x = readF32(p);
                                    y = readF32(p + 4);
                                    z = readF32(p + 8);
                                } else if (cs == 2u) {
                                    x = static_cast<float>(readI16(p));
                                    y = static_cast<float>(readI16(p + 2));
                                    z = static_cast<float>(readI16(p + 4));
                                } else {
                                    x = static_cast<float>(static_cast<int8_t>(p[0]));
                                    y = static_cast<float>(static_cast<int8_t>(p[1]));
                                    z = static_cast<float>(static_cast<int8_t>(p[2]));
                                }
                                x = x * scale + biasX;
                                y = y * scale + biasY;
                                z = z * scale + biasZ;
                                if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) {
                                    if (x < minX) minX = x;
                                    if (x > maxX) maxX = x;
                                    if (y < minY) minY = y;
                                    if (y > maxY) maxY = y;
                                    if (z < minZ) minZ = z;
                                    if (z > maxZ) maxZ = z;
                                }
                            }
                            if (minX <= maxX && minY <= maxY && minZ <= maxZ) {
                                // Convert to PVS 2D box: px = m3g_x, pz = -m3g_z
                                box.x0 = minX;
                                box.x1 = maxX;
                                box.y0 = minY;
                                box.y1 = maxY;
                                box.z0 = -maxZ;
                                box.z1 = -minZ;
                                box.cx = 0.5f * (box.x0 + box.x1);
                                box.cz = 0.5f * (box.z0 + box.z1);
                                box.hx = 0.5f * (box.x1 - box.x0);
                                box.hy = maxY - minY;
                                box.hz = 0.5f * (box.z1 - box.z0);
                                box.rad = std::sqrt(box.hx * box.hx + box.hz * box.hz);
                                box.valid = true;
                            }
                        }
                    }
                }
            }
        }
        outMeshes.push_back(box);
    }

    return !outMeshes.empty();
}

bool buildFromMeshes(const std::vector<MeshBox>& meshes,
                     std::vector<uint8_t>& outPvs,
                     AcPvsOptStats& stats) {
    const uint32_t nMeshes = static_cast<uint32_t>(meshes.size());
    if (nMeshes == 0u) {
        return false;
    }

    std::vector<MeshBox> anchors;
    buildCorridorAnchors(meshes, anchors);
    if (anchors.empty()) {
        return false;
    }

    // Precompute per-mesh culling category and calibrated max visible radius.
    // v0.88.0: Use 3D vertical height (hy & elevation above nearest road anchor) to promote
    // genuine distant scenic mountains and tall city skyline towers/landmarks into a Vista
    // tier while keeping low roadside fences/walls/props and alpha clutter strictly tight!
    struct MeshRule {
        float maxR{650.0f};
        float maxRSq{650.0f * 650.0f};
        bool isRoad{false};
        bool isTerrain{false};
        bool isVista{false};
        bool isClutter{false};
    };
    std::vector<MeshRule> rules(nMeshes);
    for (uint32_t i = 0; i < nMeshes; ++i) {
        const MeshBox& m = meshes[i];
        MeshRule& r = rules[i];
        float aboveRoad = 0.0f;
        float effHy = m.hy;
        if (m.valid && (m.matIdx == 1 || m.matIdx == 3) && !m.isAlpha) {
            float nearestY = m.y0;
            float bestD2 = std::numeric_limits<float>::max();
            for (const MeshBox& a : anchors) {
                const float adx = a.cx - m.cx;
                const float adz = a.cz - m.cz;
                const float d2 = adx * adx + adz * adz;
                if (d2 < bestD2) {
                    bestD2 = d2;
                    nearestY = 0.5f * (a.y0 + a.y1);
                }
            }
            aboveRoad = m.y1 - nearestY;
            // v0.88.0: Clamp vertical extent below road level so sub-terrain upside-down
            // reflection meshes (e.g. -125m city reflections) never inflate skyline height.
            if (m.matIdx == 3) {
                const float effY0 = std::max(m.y0, nearestY - 12.0f);
                effHy = std::max(0.0f, m.y1 - effY0);
            }
        }
        if (m.matIdx == 0 && !m.isAlpha) {
            r.isRoad = true;
            r.maxR = 1050.0f;
        } else if (m.matIdx == 1 && !m.isAlpha) {
            r.isTerrain = true;
            if (m.rad >= 450.0f) {
                r.isVista = true;
                r.maxR = 2800.0f;
            } else if (m.rad >= 200.0f || (m.hy >= 40.0f && aboveRoad >= 28.0f)) {
                r.isVista = true;
                r.maxR = 2200.0f;
            } else {
                r.maxR = (m.rad >= 180.0f) ? 1100.0f : 980.0f;
            }
        } else if (m.isAlpha || m.matIdx == 4) {
            r.isClutter = true;
            r.maxR = (m.rad >= 80.0f) ? 540.0f : 420.0f;
        } else if (m.matIdx == 3) {
            const float aspectH = effHy / std::max(m.rad, 1.0f);
            if (effHy >= 18.0f && aboveRoad >= 22.0f && aspectH >= 0.12f) {
                r.isVista = true;
                r.maxR = (effHy >= 45.0f) ? 1650.0f : 1350.0f;
            } else {
                r.maxR = (m.rad >= 120.0f) ? 720.0f : 620.0f;
            }
        } else if (m.matIdx == 2) {
            r.maxR = (m.rad >= 120.0f) ? 620.0f : 500.0f;
        } else {
            r.maxR = 650.0f;
        }
        r.maxRSq = r.maxR * r.maxR;
    }

    // Single-pass adaptive cell size using sparse road-corridor cell stamping.
    // Because we cap each cell at <= kMaxEntriesPerCell entries, worst-case file
    // size is bounded upfront, avoiding expensive multi-pass full PVS rebuilds!
    const uint32_t capPerCell = std::min(nMeshes, kMaxEntriesPerCell);
    const uint32_t maxCellsByBytes =
        (kMaxPvsBytes - 0x20u - 20u) / (16u + capPerCell * 8u);
    const uint32_t targetMaxCells = std::max<uint32_t>(
        1u, std::min(kMaxGridCells, maxCellsByBytes));

    float cellSize = 48.0f;
    std::vector<CellCoord> activeCells;
    while (cellSize <= 4096.0f) {
        if (stampCorridorCells(anchors, cellSize, targetMaxCells, activeCells)) {
            break;
        }
        cellSize *= 1.25f;
    }
    if (activeCells.empty()) {
        // Fallback: single cell covering full anchor bounds
        float minX = anchors[0].x0, maxX = anchors[0].x1;
        float minZ = anchors[0].z0, maxZ = anchors[0].z1;
        for (const MeshBox& b : anchors) {
            minX = std::min(minX, b.x0);
            maxX = std::max(maxX, b.x1);
            minZ = std::min(minZ, b.z0);
            maxZ = std::max(maxZ, b.z1);
        }
        cellSize = std::max(48.0f, std::max(maxX - minX, maxZ - minZ) + 64.0f);
        activeCells.push_back(CellCoord{
            static_cast<int32_t>(std::floor(minZ / cellSize)),
            static_cast<int32_t>(std::floor(minX / cellSize)),
        });
    }

    std::vector<int32_t> cellCoords;
    std::vector<uint32_t> ranges;
    std::vector<PvsEntry> entries;
    std::vector<PvsEntry> cellEntries;
    cellCoords.reserve(activeCells.size() * 2u);
    ranges.reserve(activeCells.size() * 2u);
    entries.reserve(activeCells.size() * std::min<size_t>(capPerCell, 160u));
    cellEntries.reserve(nMeshes);

    for (const CellCoord& cc : activeCells) {
        const float cMinX = static_cast<float>(cc.cx) * cellSize;
        const float cMaxX = cMinX + cellSize;
        const float cCenterX = cMinX + 0.5f * cellSize;
        const float cMinZ = static_cast<float>(cc.cz) * cellSize;
        const float cMaxZ = cMinZ + cellSize;
        const float cCenterZ = cMinZ + 0.5f * cellSize;

        cellEntries.clear();
        for (uint32_t mi = 0; mi < nMeshes; ++mi) {
            const MeshBox& m = meshes[mi];
            if (!m.valid) {
                cellEntries.push_back(PvsEntry{mi, 0xFFFFu, 20u});
                continue;
            }
            const float dx = std::max(0.0f, std::fabs(m.cx - cCenterX) - m.hx);
            const float dz = std::max(0.0f, std::fabs(m.cz - cCenterZ) - m.hz);
            const float distSq = dx * dx + dz * dz;
            const MeshRule& r = rules[mi];
            if (distSq > r.maxRSq) {
                continue;
            }
            const float dist = std::sqrt(distSq);
            const uint16_t mask = computeDirectionalMask(cMinX, cMaxX, cMinZ, cMaxZ, m, cellSize);

            float score = (r.isRoad || r.isTerrain)
                              ? (175.0f * (m.rad + 4.0f) / (dist + 8.0f))
                              : (95.0f * (std::min(m.rad, 95.0f) + 4.0f) / (dist + 16.0f));
            if (r.isRoad) {
                if (dist < 140.0f && score < 180.0f) score = 180.0f;
                else if (dist < 320.0f && score < 55.0f) score = 55.0f;
                else if (dist > 360.0f && score > 44.0f) score = 44.0f;
            } else if (r.isTerrain) {
                if (dist < 110.0f && score < 90.0f) score = 90.0f;
                else if (dist > 220.0f && score > 42.0f) score = 42.0f;
                if (r.isVista && dist > 220.0f && score < 26.0f) score = 26.0f;
            } else {
                if (dist > 220.0f && score > 40.0f) score = 40.0f;
                if (r.isVista && dist > 220.0f && score < 24.0f) score = 24.0f;
            }
            if (dist < 180.0f && score < 14.0f) {
                score = 14.0f;
            }
            if (r.isClutter && dist > 90.0f && score > 34.0f) {
                score = 34.0f;
            }
            if (score < 2.0f) score = 2.0f;
            if (score > 1200.0f) score = 1200.0f;
            cellEntries.push_back(PvsEntry{
                mi, mask, static_cast<uint16_t>(std::lround(score))});
        }

        if (cellEntries.empty()) {
            continue;
        }
        std::sort(cellEntries.begin(), cellEntries.end(),
                  [](const PvsEntry& a, const PvsEntry& b) {
                      return (a.score != b.score) ? (a.score > b.score) : (a.meshId < b.meshId);
                  });

        if (cellEntries.size() > kMaxEntriesPerCell) {
            // Keep top kMaxEntriesPerCell by score (road/terrain already score-pinned).
            cellEntries.resize(kMaxEntriesPerCell);
        }

        const uint32_t start = static_cast<uint32_t>(entries.size());
        const uint32_t cnt = static_cast<uint32_t>(cellEntries.size());
        cellCoords.push_back(cc.cx);
        cellCoords.push_back(cc.cz);
        ranges.push_back(cnt);
        ranges.push_back(start);
        entries.insert(entries.end(), cellEntries.begin(), cellEntries.end());
    }

    const uint32_t ncells = static_cast<uint32_t>(cellCoords.size() / 2u);
    if (ncells == 0u || entries.empty()) {
        return false;
    }

    const uint32_t newOffA = 0x20u;
    const uint32_t newOffB = newOffA + ncells * 8u;
    const uint32_t newOffC = newOffB + ncells * 8u;
    const uint32_t newOffS2 = newOffC + static_cast<uint32_t>(entries.size()) * 8u;
    const uint32_t fileSize = newOffS2 + 20u;

    outPvs.clear();
    outPvs.reserve(fileSize);
    appendU32(outPvs, kPvsMagic);
    appendU32(outPvs, kPvsVersion);
    appendF32(outPvs, cellSize);
    appendU32(outPvs, ncells);
    appendU32(outPvs, newOffA);
    appendU32(outPvs, newOffB);
    appendU32(outPvs, newOffC);
    appendU32(outPvs, newOffS2);
    for (int32_t v : cellCoords) appendI32(outPvs, v);
    for (uint32_t v : ranges) appendU32(outPvs, v);

    uint64_t newMaskSum = 0u;
    uint32_t newHighScore = 0u;
    for (const PvsEntry& e : entries) {
        appendU32(outPvs, e.meshId);
        appendU16(outPvs, e.mask);
        appendU16(outPvs, e.score);
        newMaskSum += static_cast<uint64_t>(popcount16(e.mask));
        if (e.score >= 48u) ++newHighScore;
    }
    appendU32(outPvs, 0u);
    appendU32(outPvs, fileSize);
    appendU32(outPvs, fileSize);
    appendU32(outPvs, fileSize);
    appendU32(outPvs, fileSize);

    stats.rebuilt = true;
    stats.newCells = ncells;
    stats.newEntries = static_cast<uint32_t>(entries.size());
    stats.newBytes = static_cast<uint32_t>(outPvs.size());
    stats.newCellSize = cellSize;
    stats.newMaskBitsAvg = static_cast<float>(newMaskSum) / static_cast<float>(entries.size());
    stats.newPctScGe48 = 100.0f * static_cast<float>(newHighScore) / static_cast<float>(entries.size());
    return outPvs.size() == fileSize;
}

}  // namespace

bool buildAcTrackPvsBytes(const uint8_t* m3gData, size_t m3gSize,
                          std::vector<uint8_t>& outPvs,
                          AcPvsOptStats* statsOut) {
    AcPvsOptStats stats{};
    std::vector<MeshBox> meshes;
    if (!parseM3gMeshes(m3gData, m3gSize, meshes)) {
        if (statsOut) *statsOut = stats;
        return false;
    }
    stats.meshCount = static_cast<uint32_t>(meshes.size());
    const bool ok = buildFromMeshes(meshes, outPvs, stats);
    if (statsOut) *statsOut = stats;
    return ok;
}

bool optimizeAcTrackPvsBytes(const uint8_t* m3gData, size_t m3gSize,
                             const uint8_t* origPvsData, size_t origPvsSize,
                             std::vector<uint8_t>& outPvs,
                             AcPvsOptStats* statsOut) {
    AcPvsOptStats stats{};
    if (m3gData == nullptr || origPvsData == nullptr || origPvsSize < 0x20u + 20u) {
        if (statsOut) *statsOut = stats;
        return false;
    }

    const uint32_t magic = readU32(origPvsData + 0);
    const uint32_t ver = readU32(origPvsData + 4);
    const float origCs = readF32(origPvsData + 8);
    const uint32_t origNcells = readU32(origPvsData + 12);
    const uint32_t offA = readU32(origPvsData + 16);
    const uint32_t offB = readU32(origPvsData + 20);
    const uint32_t offC = readU32(origPvsData + 24);
    const uint32_t offS2 = readU32(origPvsData + 28);

    if (magic != kPvsMagic || ver != kPvsVersion ||
        offA < 0x20u || offB < offA || offC < offB || offS2 < offC ||
        offS2 + 20u > origPvsSize) {
        if (statsOut) *statsOut = stats;
        return false;
    }

    const uint32_t origEntryCount = (offS2 - offC) / 8u;
    stats.origCells = origNcells;
    stats.origEntries = origEntryCount;
    stats.origBytes = static_cast<uint32_t>(origPvsSize);
    stats.origCellSize = origCs;

    if (origEntryCount == 0u) {
        if (statsOut) *statsOut = stats;
        return false;
    }

    // Check max mesh ID and measure how over-permissive the original PVS is.
    uint32_t maxMid = 0u;
    uint32_t fullMaskCount = 0u;
    uint32_t highScoreCount = 0u;
    uint64_t maskBitsSum = 0u;
    for (uint32_t i = 0; i < origEntryCount; ++i) {
        const uint8_t* ep = origPvsData + offC + static_cast<size_t>(i) * 8u;
        const uint32_t mid = readU32(ep);
        const uint16_t mask = readU16(ep + 4);
        const uint16_t sc = readU16(ep + 6);
        if (mid > maxMid) maxMid = mid;
        if (mask == 0xFFFFu) ++fullMaskCount;
        if (sc >= 48u) ++highScoreCount;
        maskBitsSum += static_cast<uint64_t>(popcount16(mask));
    }

    stats.origMaskBitsAvg = static_cast<float>(maskBitsSum) / static_cast<float>(origEntryCount);
    stats.origPctScGe48 = 100.0f * static_cast<float>(highScoreCount) / static_cast<float>(origEntryCount);
    const float pctFullMask = 100.0f * static_cast<float>(fullMaskCount) / static_cast<float>(origEntryCount);

    // Rebuild ONLY if over-permissive: (>80% full 0xFFFF mask AND >80% high score >=48)
    // OR (>95% full 0xFFFF mask AND avg entries/cell > 280).
    // Already-optimized PVS files (including 40-70km tracks with large cells) skip in 0ms!
    const float avgPerCell = (origNcells > 0u)
        ? (static_cast<float>(origEntryCount) / static_cast<float>(origNcells))
        : 0.0f;
    const bool needsRebuild =
        (pctFullMask > 80.0f && stats.origPctScGe48 > 80.0f) ||
        (pctFullMask > 95.0f && avgPerCell > static_cast<float>(kMaxEntriesPerCell + 20u));
    if (!needsRebuild) {
        if (statsOut) *statsOut = stats;
        return false;
    }

    std::vector<MeshBox> meshes;
    if (!parseM3gMeshes(m3gData, m3gSize, meshes)) {
        if (statsOut) *statsOut = stats;
        return false;
    }

    const uint32_t nMeshes = static_cast<uint32_t>(meshes.size());
    stats.meshCount = nMeshes;
    if (nMeshes == 0u || nMeshes != maxMid + 1u) {
        if (statsOut) *statsOut = stats;
        return false;
    }

    const bool ok = buildFromMeshes(meshes, outPvs, stats);
    if (statsOut) *statsOut = stats;
    return ok;
}

}  // namespace ac_pvs
}  // namespace rr3
