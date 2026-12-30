#pragma once

namespace rr3 {

struct NextPostParams {
    float fxaaStrength{0.0f};     // 0..1 (branchless FXAA 3.11 edge AA before CAS)
    float casStrength{0.0f};      // 0..1 (AMD FidelityFX CAS)
    float bloomIntensity{0.0f};   // 0..1 (1/4-res separable physical HDR bloom)
    float bloomThreshold{0.84f};  // soft knee bright-pass threshold
    float acesStrength{0.0f};     // 0..1 (white-normalized ACES filmic tone map)
    int lookStyle{0};             // 0=Stock, 1=Next Realism, 2=Cinema, 3=Vivid
    float ssaoStrength{0.0f};     // 0..1 (1/2-res live depth-buffer contact SSAO + aerial depth)
    float ssrStrength{0.0f};      // 0..1 (1/2-res live depth-buffer road/floor SSR)
    unsigned int depthTex{0u};    // live 3D scene depth texture (GL_DEPTH24_STENCIL8)
    int depthW{0};
    int depthH{0};
    bool depthReversed{true};     // true = Reversed-Z (1=near, 0=far)
    unsigned int cockpitDepthTex{0u}; // hardware-exact pre-track player cockpit depth mask
    int weatherMode{0};           // 0=Auto/Off, 1=Clear, 2=Sunset, 3=Windy, 4=Rain, 5=Thunderstorm, 6=Cycle
    bool isCockpitView{false};    // true when active RaceCamera is Cockpit (view == 1)
    float speedNorm{0.0f};        // [0..1] live car speed for windshield rain airflow
    float steerNorm{0.0f};        // [-1..+1] live steering axis for lateral windshield droplet smear
    float slipNorm{0.0f};         // [0..1] normalized drift/wheelspin intensity for spray/dust haze
    int surfaceType{0};           // 0=Tarmac, 1=Gravel, 2=Dirt, 3=Grass, 4=Concrete, 5=Snow
    int wiperMode{0};             // 0=Auto (Rain/Storm), 1=Fast, 2=Off

    bool isActive() const {
        return fxaaStrength > 0.001f || casStrength > 0.001f ||
               bloomIntensity > 0.001f || acesStrength > 0.001f ||
               lookStyle > 0 || ssaoStrength > 0.001f || ssrStrength > 0.001f ||
               weatherMode > 0;
    }
};

// Lock-free weather runtime telemetry shared with physics (wet grip) & FMOD audio (rain/wind/thunder SFX).
int weatherEffectiveMode();         // 0=Off, 1=Clear, 2=Sunset, 3=Windy, 4=Rain, 5=Thunderstorm
float weatherEffectiveIntensity();  // 0..1
unsigned int weatherThunderSeq();   // Increments on every lightning strike!
void resetWeatherAudioClock();
void clearWeatherRuntime();         // Silences weather visuals & audio outside live unpaused races!

// Applies the unified Real Racing Next post-process pipeline (1/2-res Depth SSAO
// + Depth Aerial Perspective + Optional Wet/Floor SSR + 1/4-res HDR Bloom +
// AMD FidelityFX CAS + White-Normalized ACES Filmic Tone Mapping + Grading)
// to FBO 0 before the Switch overlay and eglSwapBuffers.
void applyCasSharpenPass(int screenWidth, int screenHeight,
                         const NextPostParams& params);

// Convenience single-parameter overload (CAS sharpening only).
void applyCasSharpenPass(int screenWidth, int screenHeight, float strength);

// Releases GL resources allocated by applyCasSharpenPass.
void releaseCasSharpenGl();

}  // namespace rr3
