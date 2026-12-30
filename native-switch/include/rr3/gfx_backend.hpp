#ifndef RR3_GFX_BACKEND_HPP
#define RR3_GFX_BACKEND_HPP

// Runtime-selectable graphics backend for the rehosted guest.
//
// The NRO ships with devkitPro's Mesa (nouveau/DRM) as the only real EGL/GLES2
// implementation, because that is the path real Switch hardware needs. On an
// emulator with no DRM device that path is a dead end: eglInitialize spins.
//
// This layer keeps both backends in the binary and picks one per process:
//
//   RR3_GFX unset (or anything but "null")  -> Mesa, byte-for-byte the old path
//   RR3_GFX=null                            -> the null/recording backend
//
// The selection is made once, on the first graphics call, and never changes.
// The conf file is only consulted when the environment variable is absent, so
// the default really is "Mesa" and the emulator path is strictly opt-in.

#include <cstddef>
#include <cstdint>

namespace rr3 {

enum class GfxBackend {
    kMesa,
    kNull,
};

struct GfxCounters {
    uint64_t frames = 0;             // eglSwapBuffers calls (null backend)
    uint64_t calls = 0;              // every null-backend entry point
    uint64_t drawArrays = 0;
    uint64_t drawElements = 0;
    uint64_t shaderSource = 0;       // glShaderSource calls
    uint64_t glslBytes = 0;          // total GLSL bytes handed to glShaderSource
    uint64_t shaderBinary = 0;       // glShaderBinary calls
    uint64_t binBytes = 0;           // total binary shader bytes
    uint32_t binFormat = 0;          // binaryFormat of the first blob
    uint64_t compileShader = 0;
    uint64_t linkProgram = 0;
    uint64_t programs = 0;           // glCreateProgram calls
    uint64_t shaders = 0;            // glCreateShader calls
    uint64_t textures = 0;           // glGenTextures
    uint64_t bufferBytes = 0;        // glBufferData + glBufferSubData bytes
    uint64_t texImage2D = 0;         // glTexImage2D calls
    uint64_t texImagePixels = 0;     // summed w*h of glTexImage2D
    uint32_t texFmt[4] = {0, 0, 0, 0};
    uint64_t texFmtCount[4] = {0, 0, 0, 0};
    uint64_t compressedTex = 0;      // glCompressedTexImage2D calls
    uint64_t compressedTexBytes = 0; // summed imageSize
    uint64_t compressedTexPixels = 0; // summed w*h
    uint32_t compFmt[6] = {0, 0, 0, 0, 0, 0};
    uint64_t compFmtCount[6] = {0, 0, 0, 0, 0, 0};
    uint64_t readPixels = 0;
    uint64_t guestShaderSource = 0;  // subset of shaderSource from guest code
    uint64_t glslDumps = 0;          // GLSL files actually written
    uint64_t binDumps = 0;           // binary blobs actually written
    char firstBinMagic[80] = {0};    // hex of the first 32 blob bytes
    char lastDump[64] = {0};         // most recent dump filename
};

// Resolved once per process. Cheap after the first call.
GfxBackend gfxBackend();
bool gfxNullActive();
const char* gfxBackendName();   // "mesa" / "null"
const char* gfxBackendSource(); // "default" / "env" / "file"

// "nofb=1" in rr3-gfx.conf: the console must not create a framebuffer on the
// default NWindow. Experiment knob for the Mesa eglInitialize wedge.
bool gfxSkipFramebufferUi();

// "nogo=1": never initialise the socket stack, so outbound connections fail at
// once instead of hanging. Honest failure, not a forged success -- see the
// implementation for the measurement that motivated it.
bool gfxOfflineNetwork();

// "menugate=1": report the host Cloudcell stub's byte 0x4C1 as 1, which is the
// main-menu loader gate at guest 0x12aefd8. Off by default -- the same byte also
// gates async requests at 0xab2c30, where 0 is what prevents a wedge.
bool gfxMenuGateOpen();

// "rookiehub=1": the guest's Firebase Remote Config answer for "enable_rookie"
// is TRUE.
//
// This is the front-end layout gate. The guest's FrontEnd2::EventMapScreen
// builds main_menu/main_menu_twosquare.xml (the tile hub) only when its
// predicate 0x13833cc is TRUE, and that predicate's first term is the
// RookieChampionshipManager's +8 byte, which the manager's own initialiser at
// guest 0x1382c50 fills from
// Platform.GetBooleanValueFromRemoteConfig("enable_rookie"). With the switch
// off the answer is FALSE, which is what the port has always returned.
//
// The switch is PER KEY on purpose: the guest asks the same Java method for
// fourteen other flags (enable_mtx_tile, override_client_unlock_levels,
// enable_ad_feature_crew_hire, ...), and answering TRUE for all of them would
// change gameplay, not just the menu.
bool gfxRookieHubEnabled();

// "ccdone=1": invoke the Cloudcell continuation captured by the endpoint stub.
// That is the only path that clears the guest's `pending` flag. Experiment only
// -- the record it decodes carries an assert whose accepted shape is unproven.
bool gfxCloudcellCompleteRequests();

// "ccdisp=0|1|2": how far the JNI call slots in jni_bridge.cpp go toward the
// ManagedMethod table in jni_compat/classes/.
//   0 (default) -- no dispatch; the call slots log and return, which is what
//                  they have always done.
//   1           -- resolve class and method, log the match, DO NOT call.
//   2           -- call it.
//
// The middle rung exists because the managed stubs blr back into guest code and
// a 2026-10-04 run recorded a callback that entered and never drained. Level 1
// answers "would this fire, and does the name even match" for a whole run with
// zero execution.
int gfxCloudcellDispatch();

// "objid=1": jniNewObjectV hands out one real handle per call, each carrying its
// class and enough instance space for the facade to write into, instead of the
// single shared &g_fakeObjectObject.
//
// Two things follow from the shared sentinel, and both are live defects:
// jniGetObjectClass cannot name an object's class (so instance methods arrive
// with no class and only reach a facade through a name-only guess), and any
// facade that writes instance fields writes into one byte of globals --
// aam_constructor alone stores 16.
//
// This changes every object address the guest sees, and this file records the
// guest spinning on repeated identical returns, so it is measured rather than
// assumed. jniCallVoidMethodV refuses to run at ccdisp=2 while this is off.
bool gfxObjectIdentity();

// "mkdiridem=1": guest mkdir returns success when the directory already exists.
//
// The guest logs "[FileManager::CreateDir] Error creating directory:
// .../.depot/CC_Data" because the host staged that directory out of the game
// data packs. On real hardware the game creates it itself on first run and
// mkdir succeeds, so the shape mismatch is the host's.
//
// Idempotent, not silent: EEXIST is counted, and a mkdir failing for any other
// reason still returns its error.
bool gfxMkdirIdempotent();

// "swdxt=1": the port decodes DXT1/DXT5 on the CPU and uploads the texture as
// uncompressed RGBA, instead of handing S3TC blocks to the GPU.
//
// WHY: the rival cars render magenta, and the pixels say the green channel is
// zeroed -- a normal grey/white car with its green channel gone -- so the
// texture is decoded with the wrong layout. The bytes are good (the pack
// member inflates to a valid 1024x1024 DXT1 DDS that the CPU decoder turns
// into a normal grey car), which puts the fault in the decode/upload path.
//
// Off by default until the read-back probe has measured which side is wrong:
// native-switch/source/graphics_probe.cpp draws a real texture and compares
// the GPU's pixels against the CPU's.
bool gfxSoftwareDxt();

// "percall=0|1": per-call log lines (jni-*, cc-dispatch*, scissor, viewport,
// map-app, ...). Default 0 (OFF).
//
// WHY IT EXISTS. Round chunk3 measured 42 log lines per frame, every line an
// fprintf plus fflush on the emulated SD card. Turning this off removes the
// port's own logging overhead while preserving census and event lines.
bool gfxPerCallLog();
// Recheck published asset digests against served files at launch. Opt-in.
bool gfxAssetAuditEnabled();
// Scheduled and input-triggered diagnostic frame exports.
bool gfxFrameCaptureEnabled();
// Automatic taps based on screen colors and the tutorial glove.
bool gfxUiAutoPressEnabled();

// "ccloginok=1": the Cloudcell account manager answers LoginCompleteCallback
// with success instead of an honest failure.
//
// The honest failure stops the "Invalid DeviceId!" complaint -- the callback
// is reached and understood -- but the guest then spins on the sync queue
// ("Sub Sync Queued: 10765") and the run dies. It retries because the login
// failed, not because the callback was missing.
//
// The user authorised a simulated Cloudcell backend, and EA's service is gone,
// so a local success is the only answer the guest accepts. Off by default.
bool gfxCloudcellLoginOk();

// "ccsocialok=1": the social-media session reports itself valid.
//
// The guest's Cloudcell object asks whether the session is valid, and the
// answer comes from FacebookWorker.GetSessionValid() /
// GooglePlayWorker.GetSessionValid(). In the guest's own Java,
// GetSessionValid() is "!GetAccessToken().isEmpty()" (FacebookWorker.java:129)
// -- there is no real Facebook session here and never will be.
//
// Off by default.
bool gfxCloudcellSocialOk();

// "ccmode=off|now|bg": WHICH context invokes that continuation, as opposed to
// whether it is invoked at all (ccdone). The only delivery site that existed is
// the frame loop, and the guest blocks inside frame 0 before reaching it, so:
//   off -- unchanged behaviour, the frame-loop site is still the only one
//   now -- invoke it inline inside the endpoint stub, right after the capture
//   bg  -- cloudcell_defer() it and let the existing alert-pump thread drain it
// Never returns anything but "off", "now" or "bg".
// "ccsynth=0|1": install the host's synthetic Cloudcell object (1) or let the
// guest build its own (0, the default). See gfxCloudcellSynthetic().
bool gfxCloudcellSynthetic();

// Which GL identity the guest is told it is running on. The guest classifies
// GL_RENDERER into a numeric id and the render loop waits for id 4, which is
// "renderer string contains PowerVR". See gfx_gles.cpp.
enum class GpuIdProfile { kPowerVR, kAdreno, kNative };
GpuIdProfile gfxGpuIdProfile();

// "glctxearly=1": bring a GL context up before the guest's early init, so the
// guest's one-shot glGetString(GL_VERSION) sample returns a real number. Default
// 1. See ensureEarlyGuestGlContext() for why this is not optional.
bool gfxEarlyGlContext();

// "iconfont=0": draw the game's ICON font (r3_symbols.ttf) with a text face,
// which is what the port did before it was opened as itself.  Default ON.
// The guest asks for that face only for one-character icon draws, so drawing
// them as Latin letters is the "the UI is missing characters" bug.
bool gfxIconFontEnabled();

// The screen size the port reports to the guest, or 0 for "answer the
// constant this port has always answered".  These come from the card's
// rr3-screen.txt ("platform=WxH", "ui=WxH"); an absent file means the
// historical behaviour.  The screen size is the ONLY lever on which GUI
// atlas tree the guest picks, because the guest's own filter keeps a folder
// only when width <= screenW OR height <= screenH -- see readScreenConf() in
// source/gfx/gfx_backend.cpp for the measurement and the cost.
int gfxScreenWidthOverride();
int gfxScreenHeightOverride();
int gfxUiScreenWidthOverride();
int gfxUiScreenHeightOverride();

// The size the port tells the GUEST its view is, in the onViewChangedJNI
// call.  0 means "the 1280x720 this port has always said".  This is the
// only lever on which GUI atlas tree the guest picks, because the guest's
// own filter keeps a folder only when width <= screenW || height <=
// screenH -- see readScreenConf() in source/gfx/gfx_backend.cpp.
int gfxViewWidthOverride();
int gfxViewHeightOverride();

// Whether the port OWNS an offscreen target of the view size.
//
// A view bigger than the surface is only safe when there is a real surface of
// that size to draw into: the guest lays out for the view and sets its
// viewport to it, so a viewport bigger than the buffer draws the picture in a
// corner and the rest is never drawn.  The probe creates that target (an FBO
// with a colour texture and a depth renderbuffer) before the guest's first
// view callback, and says so here; until it does, gfxViewWidth() clamps the
// view to the surface.
void gfxSetOffscreenTargetReady(bool ready);

// Updates the live native NWindow surface dimensions (1280x720 in Handheld,
// 1920x1080 in Docked). Defaults to 1280x720 until set by runGuestViewProbe.
void gfxSetRealSurfaceSize(int width, int height);
int gfxRealSurfaceWidth();
int gfxRealSurfaceHeight();

// Experimental Ultra+ preset flag (opt-in only: GraphicsPreset::UltraExp).
// Enables 4x EGL MSAA config preference with clean fallback.
void gfxSetExperimentalUltra(bool enabled);
bool gfxExperimentalUltra();

// Host-side 16x anisotropic + trilinear filtering injector.
// Active in both SwitchUltra and UltraExp so angled car liveries, badges, and
// track asphalt stay crisp without extra VRAM cost.
void gfxSetAnisoTrilinearEnabled(bool enabled);
bool gfxAnisoTrilinearEnabled();

// The view size with the port's live surface default applied (1280x720 in
// Handheld, 1920x1080 in Docked).
int gfxViewWidth();
int gfxViewHeight();

// The rectangle of the OUTPUT framebuffer in which the guest's view is
// shown.
//
// The view is FIT into the output, never stretched into it: a view whose
// aspect ratio differs from the screen's keeps its own ratio and the
// leftover space stays black -- pillarbox bars for a 4:3 view on a 16:9
// screen.  Stretching would put a 4:3 picture on a 16:9 screen and make
// every circle an ellipse.
//
// This is the SINGLE source of truth for the present blit and the touch
// mapping.  They have to agree: if the blit letterboxes and the touch
// mapping does not, a tap lands somewhere other than where the player sees
// the button.
struct GfxPresentRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

// Pure geometry: the rectangle of an `outputWidth x outputHeight` output in
// which a `viewWidth x viewHeight` view is shown, FIT and centred.
//
// Inline in the header on purpose: this is the one piece of the present path
// that can be proved without a screen, and a host test has to be able to
// reach it.
//
// The rounding is done once, on the width, so the visible rectangle keeps the
// view's aspect ratio as closely as a pixel grid allows: 720*2048/1536 is
// exactly 960 for the 4:3 case and 720*1280/720 is exactly 1280 for the
// 16:9 one.
inline GfxPresentRect gfxFitRect(int outputWidth, int outputHeight,
                                  int viewWidth, int viewHeight) {
    GfxPresentRect rect{};
    rect.width = outputWidth;
    rect.height = outputHeight;
    if (outputWidth <= 0 || outputHeight <= 0 ||
        viewWidth <= 0 || viewHeight <= 0) {
        return rect;
    }
    long long scaledWidth =
        (static_cast<long long>(outputHeight) * viewWidth) / viewHeight;
    long long scaledHeight = outputHeight;
    if (scaledWidth > outputWidth) {
        scaledWidth = outputWidth;
        scaledHeight =
            (static_cast<long long>(outputWidth) * viewHeight) / viewWidth;
    }
    if (scaledWidth < 1) {
        scaledWidth = 1;
    }
    if (scaledHeight < 1) {
        scaledHeight = 1;
    }
    rect.width = static_cast<int>(scaledWidth);
    rect.height = static_cast<int>(scaledHeight);
    rect.x = (outputWidth - rect.width) / 2;
    rect.y = (outputHeight - rect.height) / 2;
    return rect;
}

GfxPresentRect gfxPresentRect(int outputWidth, int outputHeight);

const char* gfxCloudcellCompleteMode();

// "mlstub=1": force menu-loader vtable slot 21 to the host stub even when the
// guest's own vtable is valid. Experiment knob.
bool gfxForceMenuLoaderStub();

// Accounting. gfxNoteVoidCall() is on the hot path of every null-backend
// no-op, so it must stay a single increment.
void gfxNoteVoidCall();
void gfxTickFrame();            // called from the null eglSwapBuffers
uint64_t gfxFrameCount();
const GfxCounters& gfxCounters();
void gfxLogCounters(const char* reason); // force one summary line

// Object-name allocation. Always returns non-zero and never repeats, because
// the engine uses 0 as "no object" and compares names for identity.
uint32_t gfxNextObjectId();
uint32_t gfxNextLocation();

// Per-call accounting for the hand-written entry points. These stay separate
// instead of exposing the counter struct so the invariants live in one file.
void gfxNoteProgramCreated();
void gfxNoteTexturesCreated(uint64_t count);
void gfxNoteDrawArrays();
void gfxNoteDrawElements();
void gfxNoteCompile();
void gfxNoteLink();
void gfxNoteBufferBytes(uint64_t bytes);
void gfxNoteTexImage(uint64_t width, uint64_t height, uint32_t internalFormat);
void gfxNoteCompressedTex(uint32_t internalFormat, uint64_t width, uint64_t height,
                          uint64_t bytes);
void gfxNoteReadPixels();

// Shader capture. gfxRecordShaderSource glues the count/string array into one
// NUL-terminated buffer and writes it to sdmc:/switch/ under a stable name.
void gfxNoteShaderCreated(uint32_t shader, uint32_t type);
void gfxRecordShaderSource(uint32_t shader, const char* joined, size_t length,
                           uintptr_t caller);
void gfxRecordShaderBinary(uint32_t count, uint32_t format, const void* binary,
                           size_t length, uintptr_t caller);
const char* gfxShaderSource(uint32_t shader, size_t* length);

// Null-backend eglGetProcAddress. Never returns 0: the engine dereferences the
// 321 names it resolves without a NULL check (GL_SURFACE_REPORT.md 3.3).
void* gfxProcAddress(const char* name);

// nullptr unless this port itself wraps `name`. Use this to decide whether to
// hand a guest our wrapper (accounting included) or the driver's own pointer.
void* gfxProcAddressIfWrapped(const char* name);
// Records one of the string-only names the engine actually asked for, so the
// log answers "which of the 321 does it really use" instead of guessing.
void gfxNoteUnknownProc(const char* name);

// The guest asking how big the surface is.
//
// MEASURED 2026-11-01 (q76): the guest's viewport came out 1280x720 while
// its layout was 2048x1152, and "where does the viewport come from" was
// unanswerable from the log.  This records every eglQuerySurface for the
// surface size, with the answer AND the real driver's answer, so the
// question can be settled by measurement instead of by argument.
void gfxNoteSurfaceSize(unsigned call, unsigned attribute, int answered,
                        int real, int viewWidth, int viewHeight);

// Lock-free accessors for the guest's primary full-res 3D scene depth texture
// (GL_DEPTH24_STENCIL8, e.g. 1920x1080) and its live Reversed-Z orientation,
// used by the Next post-process pipeline for half-res depth SSAO, aerial depth,
// and optional wet-track screen-space reflections (SSR).
uint32_t gfxPrimarySceneDepthTex();
int gfxPrimarySceneDepthWidth();
int gfxPrimarySceneDepthHeight();
bool gfxPrimarySceneDepthReversed();
uint8_t gfxProgramShaderFamily(uint32_t program);

// Dual-control benchmark knob (inspired by tlou-nx nothing + EXTRA_WORK):
// Configured via `bench_extra_work_us=<0..20000>` in sdmc:/switch/rr3-gfx.conf
// or `extra_work_us=<0..20000>` in sdmc:/switch/rr3-bench.conf. Default 0 (OFF).
uint32_t gfxBenchExtraWorkUs();
bool gfxBenchControlConfigured();
// Ch31 §4.1 #1 1x1 Scissor GPU bottleneck diagnostic (opt-in via rr3-bench.conf
// `bench_scissor_1x1=1` or `scissor_1x1=1`; default false, zero cost when off).
bool gfxBenchScissor1x1();

} // namespace rr3

#endif // RR3_GFX_BACKEND_HPP
