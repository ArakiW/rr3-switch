#include "rr3/guest_particles.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rr3 {
namespace particles {

namespace {

struct Prop {
    uint32_t hash{0};
    std::string value;
};

struct Table {
    std::vector<Prop> props;

    Prop* find(uint32_t hash) {
        for (Prop& p : props) {
            if (p.hash == hash) {
                return &p;
            }
        }
        return nullptr;
    }

    const Prop* find(uint32_t hash) const {
        for (const Prop& p : props) {
            if (p.hash == hash) {
                return &p;
            }
        }
        return nullptr;
    }

    void set(uint32_t hash, const std::string& val) {
        if (Prop* p = find(hash)) {
            p->value = val;
            return;
        }
        Prop np{};
        np.hash = hash;
        np.value = val;
        props.push_back(std::move(np));
    }
};

bool readU32(const uint8_t* data, size_t size, size_t& off, uint32_t& out) {
    if (off + 4u > size) {
        return false;
    }
    std::memcpy(&out, data + off, 4u);
    off += 4u;
    return true;
}

void writeU32(std::vector<uint8_t>& dst, uint32_t val) {
    const size_t pos = dst.size();
    dst.resize(pos + 4u);
    std::memcpy(dst.data() + pos, &val, 4u);
}

bool parseTableList(const uint8_t* data, size_t size, size_t& off,
                    std::vector<Table>& tables) {
    uint32_t count = 0;
    if (!readU32(data, size, off, count) || count > 4096u) {
        return false;
    }
    tables.clear();
    tables.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t propCount = 0;
        if (!readU32(data, size, off, propCount) || propCount > 512u) {
            return false;
        }
        Table t;
        t.props.reserve(propCount);
        for (uint32_t p = 0; p < propCount; ++p) {
            uint32_t h = 0;
            uint32_t slen = 0;
            if (!readU32(data, size, off, h) ||
                !readU32(data, size, off, slen) || slen > 4096u ||
                off + slen > size) {
                return false;
            }
            Prop prop{};
            prop.hash = h;
            prop.value.assign(reinterpret_cast<const char*>(data + off), slen);
            off += slen;
            t.props.push_back(std::move(prop));
        }
        tables.push_back(std::move(t));
    }
    return true;
}

void writeTableList(std::vector<uint8_t>& dst,
                    const std::vector<Table>& tables) {
    writeU32(dst, static_cast<uint32_t>(tables.size()));
    for (const Table& t : tables) {
        writeU32(dst, static_cast<uint32_t>(t.props.size()));
        for (const Prop& p : t.props) {
            writeU32(dst, p.hash);
            writeU32(dst, static_cast<uint32_t>(p.value.size()));
            if (!p.value.empty()) {
                const auto* bytes =
                    reinterpret_cast<const uint8_t*>(p.value.data());
                dst.insert(dst.end(), bytes, bytes + p.value.size());
            }
        }
    }
}

bool parseIntVal(const std::string& s, int& out) {
    if (s.empty()) {
        return false;
    }
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str()) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

bool parseFloatVal(const std::string& s, float& out) {
    if (s.empty()) {
        return false;
    }
    char* end = nullptr;
    const float v = std::strtof(s.c_str(), &end);
    if (end == s.c_str() || !std::isfinite(v)) {
        return false;
    }
    out = v;
    return true;
}

bool parseVec2Val(const std::string& s, float& a, float& b) {
    if (s.empty()) {
        return false;
    }
    float x = 0.0f;
    float y = 0.0f;
    if (std::sscanf(s.c_str(), " %f , %f", &x, &y) != 2) {
        return false;
    }
    if (!std::isfinite(x) || !std::isfinite(y)) {
        return false;
    }
    a = x;
    b = y;
    return true;
}

std::string formatInt(int v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d", v);
    return buf;
}

std::string formatFloat(float v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", v);
    return buf;
}

std::string formatVec2(float a, float b) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.1f,%.1f", a, b);
    return buf;
}

void scaleIntProp(Table& t, uint32_t hash, float factor, int minVal,
                  int maxVal) {
    Prop* p = t.find(hash);
    if (p == nullptr || p->value.empty()) {
        return;
    }
    int v = 0;
    if (!parseIntVal(p->value, v) || v <= 0) {
        return;
    }
    int nv = static_cast<int>(std::lround(static_cast<float>(v) * factor));
    nv = std::clamp(nv, minVal, maxVal);
    p->value = formatInt(nv);
}

void scaleVec2Prop(Table& t, uint32_t hash, float factor, float maxComp) {
    Prop* p = t.find(hash);
    if (p == nullptr || p->value.empty()) {
        return;
    }
    float a = 0.0f;
    float b = 0.0f;
    if (!parseVec2Val(p->value, a, b)) {
        return;
    }
    a = std::clamp(a * factor, 1.0f, maxComp);
    b = std::clamp(b * factor, 1.0f, maxComp);
    p->value = formatVec2(a, b);
}

void boostAlphaProp(Table& t, uint32_t hash, float factor, float floorVal,
                    float ceilVal) {
    Prop* p = t.find(hash);
    if (p == nullptr || p->value.empty()) {
        return;
    }
    float v = 0.0f;
    if (!parseFloatVal(p->value, v)) {
        return;
    }
    v = std::clamp(std::max(v * factor, floorVal), 0.05f, ceilVal);
    p->value = formatFloat(v);
}

bool isTireSmokeEmitter(const std::string& name) {
    return name == "smoke" || name == "smoke_fast" ||
           name == "smoke_fast_front" || name == "smoke_thick" ||
           name == "smoke_thick_fast" || name == "smoke_thick_fast_front" ||
           name == "collide_smoke" || name == "smoking_engine";
}

bool isExhaustSmokeEmitter(const std::string& name) {
    return name == "exhaust_road" || name == "exhaust_muscle" ||
           name == "exhaust_race";
}

bool isDustOrSprayEmitter(const std::string& name) {
    return name == "sand" || name == "sand_fast" ||
           name == "sand_fast_front" || name == "water_spray";
}

struct SmokeTuning {
    // Tire smoke
    float tireSpawnScale;
    int tireSpawnCap;
    float tireLifeScale;
    int frontLockupLifeMs;
    float tireStartScale;
    float tireEndScale;
    float frontEndSize;
    float tireAlphaFloorMin;
    float tireAlphaFloorMax;
    float tireFastAlphaExp;
    float tireSlowAlphaExp;
    int magStart;
    int magEnd;
    int magEndTimeMs;

    // Exhaust smoke
    float exhSpawnScale;
    float exhScaleMult;
    float exhAlphaMult;
    float exhAlphaCeil;
    float exhAlphaExp;

    // Gravel dust & water spray
    float dustSpawnScale;
    float dustLifeScale;
    float dustScaleMult;
};

SmokeTuning tuningForLevel(platform::SmokeLevel level) {
    switch (level) {
        case platform::SmokeLevel::Enhanced:
            return SmokeTuning{
                // Tire smoke (~1.4x richer, swaps to smoke_thick texture,
                // cures fast -8 alpha dropoff & 100ms front-lockup vanish)
                1.35f, 48, 1.30f, 380, 1.35f, 1.35f, 55.0f,
                0.76f, 0.96f, -1.6f, -1.4f, 58, 24, 4200,
                // Exhaust
                1.25f, 1.35f, 1.65f, 0.85f, -1.8f,
                // Dust/spray
                1.20f, 1.20f, 1.25f,
            };
        case platform::SmokeLevel::Thick:
            return SmokeTuning{
                // Heavy billowing motorsport drift smoke (linear fade)
                1.65f, 58, 1.55f, 680, 1.65f, 1.65f, 75.0f,
                0.88f, 1.00f, 1.0f, 1.2f, 72, 30, 5400,
                // Exhaust
                1.45f, 1.65f, 2.20f, 0.92f, -1.1f,
                // Dust/spray
                1.35f, 1.35f, 1.45f,
            };
        case platform::SmokeLevel::DriftMax:
            return SmokeTuning{
                // Cinema burnout / drift wall of smoke (ease-in fade holds
                // dense white clouds before dissolving smoothly)
                2.00f, 68, 1.85f, 1000, 1.95f, 1.95f, 98.0f,
                0.96f, 1.00f, 1.8f, 2.0f, 85, 36, 6500,
                // Exhaust
                1.70f, 1.95f, 2.80f, 0.98f, 1.0f,
                // Dust/spray
                1.55f, 1.50f, 1.70f,
            };
        case platform::SmokeLevel::Original:
        default:
            return SmokeTuning{
                1.0f, 40, 1.0f, 100, 1.0f, 1.0f, 30.0f,
                0.0f, 0.0f, -8.0f, -3.0f, 30, 10, 3200,
                1.0f, 1.0f, 1.0f, 1.0f, -3.0f,
                1.0f, 1.0f, 1.0f,
            };
    }
}

void enhanceTireSmoke(Table& t, const std::string& name,
                      const SmokeTuning& cfg) {
    // Upgrade thin stock "smoke" appearance to RR3's built-in dense cloud
    // texture "smoke_thick" (effects/particles/particle_smoke_thick.pvr).
    if (Prop* app = t.find(kHashAppearance)) {
        if (app->value == "smoke") {
            app->value = "smoke_thick";
        }
    }

    const bool isFront =
        (name == "smoke_fast_front" || name == "smoke_thick_fast_front");
    const bool isFast =
        (name.find("_fast") != std::string::npos || name == "collide_smoke");

    scaleIntProp(t, kHashSpawnRateMin, cfg.tireSpawnScale, 1, cfg.tireSpawnCap);
    scaleIntProp(t, kHashSpawnRateMax, cfg.tireSpawnScale, 1, cfg.tireSpawnCap);

    if (isFront) {
        t.set(kHashLifeMin, formatInt(cfg.frontLockupLifeMs));
        t.set(kHashScaleEndMin, formatVec2(cfg.frontEndSize, cfg.frontEndSize));
        t.set(kHashScaleEndMax,
              formatVec2(cfg.frontEndSize * 1.2f, cfg.frontEndSize * 1.2f));
    } else {
        scaleIntProp(t, kHashLifeMin, cfg.tireLifeScale, 500, 9000);
        scaleVec2Prop(t, kHashScaleEndMin, cfg.tireEndScale, 260.0f);
        scaleVec2Prop(t, kHashScaleEndMax, cfg.tireEndScale, 300.0f);
    }

    scaleVec2Prop(t, kHashScaleStartMin, cfg.tireStartScale, 48.0f);
    scaleVec2Prop(t, kHashScaleStartMax, cfg.tireStartScale, 64.0f);

    // Ensure Alpha_Start_Min/Max are populated & dense (collide_smoke leaves
    // them empty in stock particles.bin and falls back to default=1).
    if (Prop* amin = t.find(kHashAlphaStartMin);
        amin != nullptr && !amin->value.empty()) {
        boostAlphaProp(t, kHashAlphaStartMin, 1.25f, cfg.tireAlphaFloorMin,
                       1.0f);
    } else {
        t.set(kHashAlphaStartMin, formatFloat(cfg.tireAlphaFloorMin));
    }
    if (Prop* amax = t.find(kHashAlphaStartMax);
        amax != nullptr && !amax->value.empty()) {
        boostAlphaProp(t, kHashAlphaStartMax, 1.20f, cfg.tireAlphaFloorMax,
                       1.0f);
    } else {
        t.set(kHashAlphaStartMax, formatFloat(cfg.tireAlphaFloorMax));
    }

    // RR3 alpha curve (libRealRacing3.so @ 0x11B98A0):
    //   exp < 0 => u = 1 - (1 - t)^(-exp) (ease-out, fades immediately!)
    //   exp > 0 => u = t^exp              (ease-in, holds thick smoke!)
    t.set(kHashAlphaExponent,
          formatFloat(isFast ? cfg.tireFastAlphaExp : cfg.tireSlowAlphaExp));

    if (!isFront && name != "collide_smoke") {
        t.set(kHashMagnetismStart, formatInt(cfg.magStart));
        t.set(kHashMagnetismEnd, formatInt(cfg.magEnd));
        t.set(kHashMagnetismEndTime, formatInt(cfg.magEndTimeMs));
    }
}

void enhanceExhaustSmoke(Table& t, const SmokeTuning& cfg) {
    scaleIntProp(t, kHashSpawnRateMin, cfg.exhSpawnScale, 1, 24);
    scaleIntProp(t, kHashSpawnRateMax, cfg.exhSpawnScale, 1, 32);
    scaleVec2Prop(t, kHashScaleStartMin, cfg.exhScaleMult, 12.0f);
    scaleVec2Prop(t, kHashScaleStartMax, cfg.exhScaleMult, 16.0f);
    scaleVec2Prop(t, kHashScaleEndMin, cfg.exhScaleMult, 40.0f);
    scaleVec2Prop(t, kHashScaleEndMax, cfg.exhScaleMult, 64.0f);
    boostAlphaProp(t, kHashAlphaStartMin, cfg.exhAlphaMult, 0.22f,
                   cfg.exhAlphaCeil);
    boostAlphaProp(t, kHashAlphaStartMax, cfg.exhAlphaMult, 0.36f,
                   cfg.exhAlphaCeil);
    t.set(kHashAlphaExponent, formatFloat(cfg.exhAlphaExp));
}

void enhanceDustOrSpray(Table& t, const SmokeTuning& cfg,
                        ParticleEnvMode envMode) {
    const bool rallyLoose =
        (envMode == ParticleEnvMode::RallyGravel ||
         envMode == ParticleEnvMode::RallyDirt);
    const float spawnBoost = rallyLoose ? 1.45f : (envMode == ParticleEnvMode::WetRain ? 1.25f : 1.0f);
    const float lifeBoost = rallyLoose ? 1.35f : (envMode == ParticleEnvMode::WetRain ? 0.85f : 1.0f);
    const float scaleBoost = rallyLoose ? 1.35f : (envMode == ParticleEnvMode::WetRain ? 1.20f : 1.0f);
    scaleIntProp(t, kHashSpawnRateMin, cfg.dustSpawnScale * spawnBoost, 1, 72);
    scaleIntProp(t, kHashSpawnRateMax, cfg.dustSpawnScale * spawnBoost, 1, 84);
    scaleIntProp(t, kHashLifeMin, cfg.dustLifeScale * lifeBoost, 200, 7500);
    scaleVec2Prop(t, kHashScaleStartMin, cfg.dustScaleMult * scaleBoost, 48.0f);
    scaleVec2Prop(t, kHashScaleEndMin, cfg.dustScaleMult * scaleBoost, 280.0f);
    scaleVec2Prop(t, kHashScaleEndMax, cfg.dustScaleMult * scaleBoost, 360.0f);
    if (rallyLoose) {
        boostAlphaProp(t, kHashAlphaStartMin, 1.25f, 0.84f, 1.0f);
        boostAlphaProp(t, kHashAlphaStartMax, 1.20f, 0.96f, 1.0f);
        t.set(kHashAlphaExponent, formatFloat(0.6f));
    }
}

bool applyEnvAppearanceTint(Table& app, ParticleEnvMode envMode) {
    if (envMode == ParticleEnvMode::DryTarmac) {
        return false;
    }
    const Prop* nameProp = app.find(kHashName);
    if (nameProp == nullptr) {
        return false;
    }
    const std::string& name = nameProp->value;
    const bool isSmokeApp = (name == "smoke" || name == "smoke_thick");
    const bool isSandApp = (name == "sand");
    if (!isSmokeApp && !isSandApp) {
        return false;
    }
    if (envMode == ParticleEnvMode::WetRain) {
        if (isSmokeApp) {
            // Cool silver-blue translucent rain spray / tire rooster-tail mist
            app.set(kHashColourMin, "0.74,0.82,0.92");
            app.set(kHashColourMax, "0.92,0.96,1.00");
            return true;
        }
        return false;
    }
    if (envMode == ParticleEnvMode::RallyGravel) {
        // Warm dusty rally gravel plumes on both tire-slip smoke & sand emitters
        app.set(kHashColourMin, isSandApp ? "0.64,0.55,0.43" : "0.68,0.59,0.47");
        app.set(kHashColourMax, isSandApp ? "0.86,0.78,0.65" : "0.88,0.80,0.68");
        return true;
    }
    if (envMode == ParticleEnvMode::RallyDirt) {
        // Rich earthy ochre-brown rally dirt plumes
        app.set(kHashColourMin, isSandApp ? "0.50,0.36,0.22" : "0.55,0.40,0.26");
        app.set(kHashColourMax, isSandApp ? "0.74,0.56,0.38" : "0.78,0.61,0.43");
        return true;
    }
    return false;
}

void adaptTireEmitterForEnv(Table& t, const std::string& name,
                            ParticleEnvMode envMode) {
    if (envMode == ParticleEnvMode::DryTarmac || name == "smoking_engine") {
        return;
    }
    if (envMode == ParticleEnvMode::WetRain) {
        // Wet rain spray disperses briskly in airy mist clouds behind spinning tires
        scaleIntProp(t, kHashSpawnRateMin, 1.15f, 1, 72);
        scaleIntProp(t, kHashSpawnRateMax, 1.15f, 1, 78);
        scaleIntProp(t, kHashLifeMin, 0.72f, 260, 5500);
        scaleVec2Prop(t, kHashScaleEndMin, 1.18f, 290.0f);
        scaleVec2Prop(t, kHashScaleEndMax, 1.22f, 340.0f);
        boostAlphaProp(t, kHashAlphaStartMin, 0.85f, 0.52f, 0.82f);
        boostAlphaProp(t, kHashAlphaStartMax, 0.90f, 0.68f, 0.92f);
    } else {
        // Rally gravel / dirt: thick lingering billowing dust trails
        scaleIntProp(t, kHashSpawnRateMin, 1.30f, 1, 74);
        scaleIntProp(t, kHashSpawnRateMax, 1.30f, 1, 82);
        scaleIntProp(t, kHashLifeMin, 1.25f, 450, 9000);
        scaleVec2Prop(t, kHashScaleEndMin, 1.25f, 300.0f);
        scaleVec2Prop(t, kHashScaleEndMax, 1.28f, 360.0f);
        boostAlphaProp(t, kHashAlphaStartMin, 1.15f, 0.82f, 1.0f);
        boostAlphaProp(t, kHashAlphaStartMax, 1.10f, 0.95f, 1.0f);
    }
}

}  // namespace

uint32_t hashParticleKey(const char* key) {
    if (key == nullptr || key[0] == '\0') {
        return 0u;
    }
    const size_t len = std::strlen(key);
    const int32_t c0 = static_cast<int8_t>(key[0]);
    uint32_t h = static_cast<uint32_t>(c0) << 7;
    for (size_t i = 0; i < len; ++i) {
        const uint32_t sc = static_cast<uint32_t>(
            static_cast<int32_t>(static_cast<int8_t>(key[i])));
        h = (h * 1000003u) ^ sc;
    }
    return h ^ static_cast<uint32_t>(len);
}

bool buildEnhancedParticlesBin(const uint8_t* input, size_t inputSize,
                               platform::SmokeLevel level,
                               std::vector<uint8_t>& output,
                               PatchStats* statsOut,
                               ParticleEnvMode envMode) {
    if (input == nullptr || inputSize < 12u) {
        return false;
    }
    size_t off = 0;
    uint32_t version = 0;
    if (!readU32(input, inputSize, off, version) || version != 1u) {
        return false;
    }
    std::vector<Table> emitters;
    std::vector<Table> appearances;
    if (!parseTableList(input, inputSize, off, emitters) ||
        !parseTableList(input, inputSize, off, appearances)) {
        return false;
    }
    if (off != inputSize) {
        return false;
    }

    PatchStats stats{};
    stats.emittersTotal = static_cast<uint32_t>(emitters.size());
    stats.appearancesTotal = static_cast<uint32_t>(appearances.size());

    if (level == platform::SmokeLevel::Original &&
        envMode == ParticleEnvMode::DryTarmac) {
        output.assign(input, input + inputSize);
        if (statsOut != nullptr) {
            *statsOut = stats;
        }
        return true;
    }

    const SmokeTuning cfg = tuningForLevel(level);
    for (Table& em : emitters) {
        const Prop* nameProp = em.find(kHashName);
        if (nameProp == nullptr) {
            continue;
        }
        const std::string& name = nameProp->value;
        if (isTireSmokeEmitter(name)) {
            if (level != platform::SmokeLevel::Original) {
                enhanceTireSmoke(em, name, cfg);
            }
            adaptTireEmitterForEnv(em, name, envMode);
            ++stats.emittersModified;
        } else if (isExhaustSmokeEmitter(name)) {
            if (level != platform::SmokeLevel::Original) {
                enhanceExhaustSmoke(em, cfg);
                ++stats.emittersModified;
            }
        } else if (isDustOrSprayEmitter(name)) {
            if (level != platform::SmokeLevel::Original ||
                envMode != ParticleEnvMode::DryTarmac) {
                enhanceDustOrSpray(em, cfg, envMode);
                ++stats.emittersModified;
            }
        }
    }

    if (envMode != ParticleEnvMode::DryTarmac) {
        for (Table& app : appearances) {
            if (applyEnvAppearanceTint(app, envMode)) {
                ++stats.appearancesModified;
            }
        }
    }

    output.clear();
    output.reserve(inputSize + 1024u);
    writeU32(output, version);
    writeTableList(output, emitters);
    writeTableList(output, appearances);

    if (statsOut != nullptr) {
        *statsOut = stats;
    }
    return true;
}

}  // namespace particles
}  // namespace rr3
