#include "rr3/switch_recorder.hpp"

#include "rr3/recovery_guard.hpp"

#include <switch.h>
#include <sys/stat.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

namespace rr3 {
namespace {

constexpr const char* kRecLogPath =
    "sdmc:/switch/rr3-native-rehost.guest-view.log";
constexpr const char* kRecDirPath =
    "sdmc:/switch/rr3-native-rehost/recordings";
constexpr size_t kGrcdVideoBufSize = 0x32000u;  // Official grc:d video buffer (200 KiB)
constexpr size_t kGrcdAudioBufSize = 0x1000u;   // Official grc:d audio buffer (4 KiB)
constexpr size_t kRecThreadStackSize = 0x10000u;

Mutex g_muxMutex{};
bool g_mutexInited = false;

std::atomic<bool> g_nativeSupported{false};
std::atomic<bool> g_nativeInitialized{false};
std::atomic<bool> g_nativeEnabled{false};
std::atomic<bool> g_grcdStarted{false};
std::atomic<bool> g_grcdFailed{false};
std::atomic<bool> g_sdActive{false};
std::atomic<bool> g_shutdown{false};
std::atomic<bool> g_pendingAutoDone{false};
std::atomic<int> g_maxDurationSec{180};
std::atomic<uint64_t> g_tsDivisorToMs{1000ULL};
std::atomic<bool> g_tsCalibrated{false};

Thread g_videoThread{};
Thread g_audioThread{};
bool g_videoThreadCreated = false;
bool g_audioThreadCreated = false;

recorder::MkvStreamMuxer g_muxer;
std::vector<uint8_t> g_cachedSps;
std::vector<uint8_t> g_cachedPps;
char g_activeFileName[96]{};
char g_lastFileName[96]{};
char g_lastError[128]{};
int g_lastCompletedSec = 0;
uint64_t g_lastCompletedBytes = 0;
int g_clipCounter = 0;

void ensureMutex() {
    if (!g_mutexInited) {
        mutexInit(&g_muxMutex);
        g_mutexInited = true;
    }
}

uint64_t monotonicNowMs() {
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

uint64_t rawTsToMs(uint64_t rawTs) {
    if (rawTs == 0) {
        return monotonicNowMs();
    }
    const uint64_t div = g_tsDivisorToMs.load(std::memory_order_relaxed);
    return (div > 0) ? (rawTs / div) : (rawTs / 1000ULL);
}

void ensureRecordingsDir() {
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/rr3-native-rehost", 0777);
    mkdir(kRecDirPath, 0777);
}

void makeRecordingFilename(char* outName, size_t outCap) {
    if (outName == nullptr || outCap == 0) {
        return;
    }
    ++g_clipCounter;
    const std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
    if (now > 1577836800 && localtime_r(&now, &tmBuf) != nullptr) {
        std::snprintf(outName, outCap, "rr3-%04d%02d%02d-%02d%02d%02d.mkv",
                      tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday,
                      tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec);
    } else {
        std::snprintf(outName, outCap, "rr3-clip-%03d.mkv", g_clipCounter);
    }
}

bool ensureNativeInitialized() {
    if (g_nativeInitialized.load(std::memory_order_acquire)) {
        return true;
    }
    const AppletType atype = appletGetAppletType();
    if (atype != AppletType_Application &&
        atype != AppletType_SystemApplication) {
        g_nativeSupported.store(false, std::memory_order_release);
        appendGuestBootLine(kRecLogPath, "switch-rec-native-skip", 0,
                            static_cast<unsigned long long>(atype),
                            "not-application-applet");
        return false;
    }
    bool supported = false;
    const Result supRc = appletIsGamePlayRecordingSupported(&supported);
    if (R_FAILED(supRc) || !supported) {
        g_nativeSupported.store(false, std::memory_order_release);
        char detail[96]{};
        std::snprintf(detail, sizeof(detail), "rc=0x%x supported=%d",
                      static_cast<unsigned>(supRc), supported ? 1 : 0);
        appendGuestBootLine(kRecLogPath, "switch-rec-native-unsupported", 0,
                            static_cast<unsigned long long>(supRc), detail);
        return false;
    }
    g_nativeSupported.store(true, std::memory_order_release);

    // Manual VideoCapture mode (control.nacp[0x3035] == 0x01):
    // Allocate the 96 MiB (0x6000000) TransferMemory cleanly from our process
    // heap after startup, completely avoiding the am 2128-0007 pool crash.
    const Result initRc = appletInitializeGamePlayRecording();
    if (R_FAILED(initRc)) {
        char detail[96]{};
        std::snprintf(detail, sizeof(detail), "init_rc=0x%x",
                      static_cast<unsigned>(initRc));
        appendGuestBootLine(kRecLogPath, "switch-rec-native-init-fail", 0,
                            static_cast<unsigned long long>(initRc), detail);
        return false;
    }
    g_nativeInitialized.store(true, std::memory_order_release);
    appendGuestBootLine(kRecLogPath, "switch-rec-native-init-ok", 0, 0,
                        "manual-tmem-96mib");
    return true;
}

void finalizeActiveLocked(bool autoCompleted) {
    if (!g_muxer.isOpen()) {
        g_sdActive.store(false, std::memory_order_release);
        return;
    }
    const int sec = static_cast<int>(g_muxer.elapsedMs() / 1000ULL);
    const uint64_t bytes = g_muxer.bytesWritten();
    const uint64_t frames = g_muxer.videoFrames();
    g_muxer.close();
    g_sdActive.store(false, std::memory_order_release);

    std::snprintf(g_lastFileName, sizeof(g_lastFileName), "%s", g_activeFileName);
    g_lastCompletedSec = sec;
    g_lastCompletedBytes = bytes;
    if (autoCompleted) {
        g_pendingAutoDone.store(true, std::memory_order_release);
    }

    char detail[192]{};
    std::snprintf(detail, sizeof(detail),
                  "file=%s sec=%d frames=%llu bytes=%llu auto=%d",
                  g_lastFileName, sec,
                  static_cast<unsigned long long>(frames),
                  static_cast<unsigned long long>(bytes),
                  autoCompleted ? 1 : 0);
    appendGuestBootLine(kRecLogPath, "switch-rec-sd-saved", 0, bytes, detail);
}

void grcdVideoThreadMain(void*) {
    uint8_t* buf = static_cast<uint8_t*>(std::malloc(kGrcdVideoBufSize));
    if (buf == nullptr) {
        appendGuestBootLine(kRecLogPath, "switch-rec-vbuf-oom", 0, 0);
        return;
    }
    while (!g_shutdown.load(std::memory_order_acquire)) {
        u32 numFrames = 0;
        u32 dataSize = 0;
        u64 rawTs = 0;
        const Result rc = grcdTransfer(GrcStream_Video, buf, kGrcdVideoBufSize,
                                       &numFrames, &dataSize, &rawTs);
        if (g_shutdown.load(std::memory_order_acquire)) {
            break;
        }
        if (R_FAILED(rc) || dataSize == 0) {
            svcSleepThread(10000000ULL);  // 10 ms backoff
            continue;
        }
        const uint64_t ptsMs = rawTsToMs(rawTs);

        mutexLock(&g_muxMutex);
        // Always scan & cache live SPS/PPS so starting SD recording never has
        // to guess encoder parameters.
        const std::vector<recorder::NalSlice> nals =
            recorder::parseAnnexBNals(buf, dataSize);
        bool updatedCfg = false;
        for (const recorder::NalSlice& nal : nals) {
            if (nal.nalType == 7 && nal.size >= 4) {
                g_cachedSps.assign(nal.data, nal.data + nal.size);
                updatedCfg = true;
            } else if (nal.nalType == 8 && nal.size >= 1) {
                g_cachedPps.assign(nal.data, nal.data + nal.size);
                updatedCfg = true;
            }
        }
        if (updatedCfg && g_muxer.isOpen() && !g_muxer.hasCodecConfig() &&
            !g_cachedSps.empty() && !g_cachedPps.empty()) {
            g_muxer.setCodecConfig(g_cachedSps.data(), g_cachedSps.size(),
                                   g_cachedPps.data(), g_cachedPps.size());
        }

        if (g_sdActive.load(std::memory_order_acquire) && g_muxer.isOpen()) {
            if (!g_muxer.writeVideoFrame(buf, dataSize, ptsMs)) {
                std::snprintf(g_lastError, sizeof(g_lastError),
                              "SD write failed");
                finalizeActiveLocked(true);
            } else {
                const int maxSec = g_maxDurationSec.load(std::memory_order_relaxed);
                if (maxSec > 0 &&
                    g_muxer.elapsedMs() >=
                        static_cast<uint64_t>(maxSec) * 1000ULL) {
                    finalizeActiveLocked(true);
                }
            }
        }
        mutexUnlock(&g_muxMutex);
    }
    std::free(buf);
}

void grcdAudioThreadMain(void*) {
    uint8_t* buf = static_cast<uint8_t*>(std::malloc(kGrcdAudioBufSize));
    if (buf == nullptr) {
        appendGuestBootLine(kRecLogPath, "switch-rec-abuf-oom", 0, 0);
        return;
    }
    u64 prevRawTs = 0;
    u32 prevBytes = 0;
    while (!g_shutdown.load(std::memory_order_acquire)) {
        u32 numFrames = 0;
        u32 dataSize = 0;
        u64 rawTs = 0;
        const Result rc = grcdTransfer(GrcStream_Audio, buf, kGrcdAudioBufSize,
                                       &numFrames, &dataSize, &rawTs);
        if (g_shutdown.load(std::memory_order_acquire)) {
            break;
        }
        if (R_FAILED(rc) || dataSize == 0) {
            svcSleepThread(10000000ULL);  // 10 ms backoff
            continue;
        }
        if (!g_tsCalibrated.load(std::memory_order_relaxed) &&
            prevRawTs != 0 && rawTs > prevRawTs && prevBytes >= 384) {
            const uint64_t div = recorder::detectTimestampDivisorToMs(
                rawTs - prevRawTs, prevBytes);
            g_tsDivisorToMs.store(div, std::memory_order_relaxed);
            g_tsCalibrated.store(true, std::memory_order_relaxed);
            char cdiag[96]{};
            std::snprintf(cdiag, sizeof(cdiag),
                          "div=%llu dt=%llu bytes=%u",
                          static_cast<unsigned long long>(div),
                          static_cast<unsigned long long>(rawTs - prevRawTs),
                          static_cast<unsigned>(prevBytes));
            appendGuestBootLine(kRecLogPath, "switch-rec-ts-calibrated", 0, div,
                                cdiag);
        }
        prevRawTs = rawTs;
        prevBytes = dataSize;

        if (!g_sdActive.load(std::memory_order_acquire)) {
            continue;
        }
        const uint64_t ptsMs = rawTsToMs(rawTs);
        mutexLock(&g_muxMutex);
        if (g_sdActive.load(std::memory_order_acquire) && g_muxer.isOpen() &&
            g_muxer.hasStarted()) {
            g_muxer.writeAudioChunk(buf, dataSize, ptsMs);
        }
        mutexUnlock(&g_muxMutex);
    }
    std::free(buf);
}

inline const char* recLoc(platform::OverlayLanguage lang,
                          const char* zhS, const char* zhT,
                          const char* en, const char* ja) {
    switch (lang) {
        case platform::OverlayLanguage::ZhHant: return zhT;
        case platform::OverlayLanguage::En: return en;
        case platform::OverlayLanguage::Ja: return ja;
        case platform::OverlayLanguage::ZhHans:
        default: return zhS;
    }
}

bool ensureGrcdRunning(char* errOut, size_t errCap,
                       platform::OverlayLanguage lang) {
    if (g_grcdStarted.load(std::memory_order_acquire)) {
        return true;
    }
    if (g_grcdFailed.load(std::memory_order_acquire)) {
        if (errOut != nullptr && errCap > 0) {
            std::snprintf(
                errOut, errCap, "%s",
                recLoc(lang,
                       "grc:d 不可用 (模拟器或与 sys-dvr 冲突)",
                       "grc:d 不可用 (模擬器或與 sys-dvr 衝突)",
                       "GRC:D UNAVAILABLE (EMU OR SYSDVR)",
                       "grc:d 利用不可 (エミュ/sys-dvr競合)"));
        }
        return false;
    }

    if (!ensureNativeInitialized()) {
        if (errOut != nullptr && errCap > 0) {
            std::snprintf(
                errOut, errCap, "%s",
                recLoc(lang,
                       "需在实机安装版 NSP 下启用录屏",
                       "需在實機安裝版 NSP 下啟用錄影",
                       "REQUIRES REAL SWITCH INSTALLED NSP",
                       "実機インストール版 NSP で利用可能"));
        }
        return false;
    }
    appletSetGamePlayRecordingState(true);
    g_nativeEnabled.store(true, std::memory_order_release);

    const Result initRc = grcdInitialize();
    if (R_FAILED(initRc)) {
        g_grcdFailed.store(true, std::memory_order_release);
        char detail[96]{};
        std::snprintf(detail, sizeof(detail), "grcdInitialize rc=0x%x",
                      static_cast<unsigned>(initRc));
        appendGuestBootLine(kRecLogPath, "switch-rec-grcd-init-fail", 0,
                            static_cast<unsigned long long>(initRc), detail);
        if (errOut != nullptr && errCap > 0) {
            std::snprintf(
                errOut, errCap, "%s (0x%x)",
                recLoc(lang,
                       "grc:d 连接失败 (可能与 sys-dvr 冲突)",
                       "grc:d 連線失敗 (可能與 sys-dvr 衝突)",
                       "GRC:D INIT FAILED",
                       "grc:d 接続失敗 (sys-dvr競合の可能性)"),
                static_cast<unsigned>(initRc));
        }
        return false;
    }

    const Result beginRc = grcdBegin();
    if (R_FAILED(beginRc)) {
        grcdExit();
        g_grcdFailed.store(true, std::memory_order_release);
        char detail[96]{};
        std::snprintf(detail, sizeof(detail), "grcdBegin rc=0x%x",
                      static_cast<unsigned>(beginRc));
        appendGuestBootLine(kRecLogPath, "switch-rec-grcd-begin-fail", 0,
                            static_cast<unsigned long long>(beginRc), detail);
        if (errOut != nullptr && errCap > 0) {
            std::snprintf(
                errOut, errCap, "%s (0x%x)",
                recLoc(lang,
                       "grc:d 启动流失败 (可能已被占用)",
                       "grc:d 啟動串流失敗 (可能已被佔用)",
                       "GRC:D BEGIN FAILED",
                       "grc:d 開始失敗 (使用中の可能性)"),
                static_cast<unsigned>(beginRc));
        }
        return false;
    }

    // Spawn low-priority background readers (priority 0x36, lower than main
    // game loop priority 0x2C) so hardware capture never starves frame pacing.
    const Result vRc = threadCreate(&g_videoThread, grcdVideoThreadMain, nullptr,
                                    nullptr, kRecThreadStackSize, 0x36, -2);
    const Result aRc = threadCreate(&g_audioThread, grcdAudioThreadMain, nullptr,
                                    nullptr, kRecThreadStackSize, 0x36, -2);
    if (R_FAILED(vRc) || R_FAILED(aRc)) {
        if (R_SUCCEEDED(vRc)) threadClose(&g_videoThread);
        if (R_SUCCEEDED(aRc)) threadClose(&g_audioThread);
        grcdExit();
        g_grcdFailed.store(true, std::memory_order_release);
        if (errOut != nullptr && errCap > 0) {
            std::snprintf(
                errOut, errCap, "%s",
                recLoc(lang,
                       "创建录屏线程失败",
                       "建立錄影執行緒失敗",
                       "REC THREAD CREATE FAILED",
                       "録画スレッドの作成に失敗"));
        }
        return false;
    }
    g_videoThreadCreated = true;
    g_audioThreadCreated = true;
    threadStart(&g_videoThread);
    threadStart(&g_audioThread);

    g_grcdStarted.store(true, std::memory_order_release);
    appendGuestBootLine(kRecLogPath, "switch-rec-grcd-started", 0, 0,
                        "720p30-h264+48khz-pcm-mkv");
    return true;
}

}  // namespace

void initSwitchRecording(bool enableNative30s) {
    ensureMutex();
    g_shutdown.store(false, std::memory_order_release);
    if (!enableNative30s) {
        // Still probe support flag cleanly without allocating 96 MiB until needed.
        const AppletType atype = appletGetAppletType();
        bool supported = false;
        if ((atype == AppletType_Application ||
             atype == AppletType_SystemApplication) &&
            R_SUCCEEDED(appletIsGamePlayRecordingSupported(&supported))) {
            g_nativeSupported.store(supported, std::memory_order_release);
        }
        g_nativeEnabled.store(false, std::memory_order_release);
        return;
    }
    if (ensureNativeInitialized()) {
        const Result rc = appletSetGamePlayRecordingState(true);
        g_nativeEnabled.store(R_SUCCEEDED(rc), std::memory_order_release);
        char detail[64]{};
        std::snprintf(detail, sizeof(detail), "state=1 rc=0x%x",
                      static_cast<unsigned>(rc));
        appendGuestBootLine(kRecLogPath, "switch-rec-native-state", 0,
                            static_cast<unsigned long long>(rc), detail);
    }
}

void setNative30sRecordingEnabled(bool enabled) {
    ensureMutex();
    if (!enabled) {
        if (g_sdActive.load(std::memory_order_acquire)) {
            stopCustomSdRecording(nullptr, 0, false);
        }
        if (g_nativeInitialized.load(std::memory_order_acquire)) {
            appletSetGamePlayRecordingState(false);
        }
        g_nativeEnabled.store(false, std::memory_order_release);
        appendGuestBootLine(kRecLogPath, "switch-rec-native-state", 0, 0,
                            "state=0");
        return;
    }
    if (ensureNativeInitialized()) {
        const Result rc = appletSetGamePlayRecordingState(true);
        g_nativeEnabled.store(R_SUCCEEDED(rc), std::memory_order_release);
        char detail[64]{};
        std::snprintf(detail, sizeof(detail), "state=1 rc=0x%x",
                      static_cast<unsigned>(rc));
        appendGuestBootLine(kRecLogPath, "switch-rec-native-state", 0,
                            static_cast<unsigned long long>(rc), detail);
    }
}

bool startCustomSdRecording(int maxDurationSec, char* outStatus, size_t outCap,
                            platform::OverlayLanguage lang) {
    ensureMutex();
    if (g_sdActive.load(std::memory_order_acquire)) {
        if (outStatus != nullptr && outCap > 0) {
            std::snprintf(
                outStatus, outCap, "%s",
                recLoc(lang,
                       "SD 卡长录屏已在进行中",
                       "SD 卡長錄影已在進行中",
                       "SD RECORDING ALREADY ACTIVE",
                       "SD 録画はすでに実行中です"));
        }
        return true;
    }

    char errBuf[128]{};
    if (!ensureGrcdRunning(errBuf, sizeof(errBuf), lang)) {
        mutexLock(&g_muxMutex);
        std::snprintf(g_lastError, sizeof(g_lastError), "%s", errBuf);
        mutexUnlock(&g_muxMutex);
        if (outStatus != nullptr && outCap > 0) {
            std::snprintf(outStatus, outCap, "%s", errBuf);
        }
        return false;
    }

    ensureRecordingsDir();
    char fileName[96]{};
    makeRecordingFilename(fileName, sizeof(fileName));
    char fullPath[256]{};
    std::snprintf(fullPath, sizeof(fullPath), "%s/%s", kRecDirPath, fileName);

    const int normDur = recorder::normalizeRecordDurationSec(maxDurationSec);
    g_maxDurationSec.store(normDur, std::memory_order_release);

    mutexLock(&g_muxMutex);
    g_lastError[0] = '\0';
    if (!g_muxer.open(fullPath, 1280, 720, 30, 48000, 2)) {
        std::snprintf(
            g_lastError, sizeof(g_lastError), "%s",
            recLoc(lang,
                   "无法在 SD 卡创建录屏文件",
                   "無法在 SD 卡建立錄影檔案",
                   "FAILED TO CREATE MKV ON SD",
                   "SD に録画ファイルを作成できません"));
        mutexUnlock(&g_muxMutex);
        if (outStatus != nullptr && outCap > 0) {
            std::snprintf(outStatus, outCap, "%s", g_lastError);
        }
        return false;
    }
    if (!g_cachedSps.empty() && !g_cachedPps.empty()) {
        g_muxer.setCodecConfig(g_cachedSps.data(), g_cachedSps.size(),
                               g_cachedPps.data(), g_cachedPps.size());
    }
    std::snprintf(g_activeFileName, sizeof(g_activeFileName), "%s", fileName);
    g_pendingAutoDone.store(false, std::memory_order_release);
    g_sdActive.store(true, std::memory_order_release);
    mutexUnlock(&g_muxMutex);

    char detail[192]{};
    std::snprintf(detail, sizeof(detail), "file=%s max_sec=%d", fileName,
                  normDur);
    appendGuestBootLine(kRecLogPath, "switch-rec-sd-start", 0,
                        static_cast<unsigned long long>(normDur), detail);

    if (outStatus != nullptr && outCap > 0) {
        if (normDur > 0) {
            std::snprintf(
                outStatus, outCap,
                recLoc(lang,
                       "已开始 SD 卡录屏 (%d 分钟): %s",
                       "已開始 SD 卡錄影 (%d 分鐘): %s",
                       "SD REC STARTED (%d MIN): %s",
                       "SD 録画を開始 (%d 分): %s"),
                normDur / 60, fileName);
        } else {
            std::snprintf(
                outStatus, outCap,
                recLoc(lang,
                       "已开始不限时录屏 (再按 A 停止): %s",
                       "已開始不限時錄影 (再按 A 停止): %s",
                       "SD REC STARTED (MANUAL STOP): %s",
                       "無制限録画を開始 (A で停止): %s"),
                fileName);
        }
    }
    return true;
}

bool startCustomSdRecording(int maxDurationSec, char* outStatus, size_t outCap,
                            bool zh) {
    return startCustomSdRecording(
        maxDurationSec, outStatus, outCap,
        zh ? platform::OverlayLanguage::ZhHans : platform::OverlayLanguage::En);
}

bool stopCustomSdRecording(char* outStatus, size_t outCap,
                           platform::OverlayLanguage lang) {
    ensureMutex();
    if (!g_sdActive.load(std::memory_order_acquire)) {
        if (outStatus != nullptr && outCap > 0) {
            std::snprintf(
                outStatus, outCap, "%s",
                recLoc(lang,
                       "当前未在录制",
                       "目前未在錄製",
                       "NO ACTIVE RECORDING",
                       "現在録画していません"));
        }
        return false;
    }
    mutexLock(&g_muxMutex);
    finalizeActiveLocked(false);
    char savedName[96]{};
    std::snprintf(savedName, sizeof(savedName), "%s", g_lastFileName);
    const int sec = g_lastCompletedSec;
    const uint64_t mb = g_lastCompletedBytes / (1024ULL * 1024ULL);
    mutexUnlock(&g_muxMutex);

    if (outStatus != nullptr && outCap > 0) {
        std::snprintf(
            outStatus, outCap,
            recLoc(lang,
                   "录屏已保存 (%d秒/%lluMB): recordings/%s",
                   "錄影已儲存 (%d秒/%lluMB): recordings/%s",
                   "SAVED (%ds/%lluMB): recordings/%s",
                   "録画保存完了 (%d秒/%lluMB): recordings/%s"),
            sec, static_cast<unsigned long long>(mb), savedName);
    }
    return true;
}

bool stopCustomSdRecording(char* outStatus, size_t outCap, bool zh) {
    return stopCustomSdRecording(
        outStatus, outCap,
        zh ? platform::OverlayLanguage::ZhHans : platform::OverlayLanguage::En);
}

bool serviceSwitchRecordingOnFrame(unsigned long long /*frame*/, char* outToast,
                                   size_t outToastCap,
                                   platform::OverlayLanguage lang) {
    if (!g_pendingAutoDone.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }
    if (outToast != nullptr && outToastCap > 0) {
        ensureMutex();
        mutexLock(&g_muxMutex);
        const int sec = g_lastCompletedSec;
        const uint64_t mb = g_lastCompletedBytes / (1024ULL * 1024ULL);
        char name[96]{};
        std::snprintf(name, sizeof(name), "%s", g_lastFileName);
        mutexUnlock(&g_muxMutex);
        std::snprintf(
            outToast, outToastCap,
            recLoc(lang,
                   "SD 长录屏已保存 (%d:%02d / %lluMB): %s",
                   "SD 長錄影已儲存 (%d:%02d / %lluMB): %s",
                   "SD REC SAVED (%d:%02d / %lluMB): %s",
                   "SD 録画保存 (%d:%02d / %lluMB): %s"),
            sec / 60, sec % 60,
            static_cast<unsigned long long>(mb), name);
    }
    return true;
}

bool serviceSwitchRecordingOnFrame(unsigned long long frame, char* outToast,
                                   size_t outToastCap, bool zh) {
    return serviceSwitchRecordingOnFrame(
        frame, outToast, outToastCap,
        zh ? platform::OverlayLanguage::ZhHans : platform::OverlayLanguage::En);
}

void shutdownSwitchRecording() {
    ensureMutex();
    g_shutdown.store(true, std::memory_order_release);
    mutexLock(&g_muxMutex);
    if (g_muxer.isOpen()) {
        finalizeActiveLocked(false);
    }
    mutexUnlock(&g_muxMutex);
    if (g_nativeInitialized.load(std::memory_order_acquire)) {
        appletSetGamePlayRecordingState(false);
    }
    // Note: grcdTransfer() is a blocking IPC wait on Horizon OS, so we do NOT
    // block app teardown waiting on grcd threads after closing the MKV file;
    // the OS cleanly reclaims threads and TransferMemory on process exit.
}

SwitchRecordingStatus getSwitchRecordingStatus() {
    SwitchRecordingStatus st{};
    st.nativeSupported = g_nativeSupported.load(std::memory_order_acquire);
    st.nativeInitialized = g_nativeInitialized.load(std::memory_order_acquire);
    st.nativeEnabled = g_nativeEnabled.load(std::memory_order_acquire);
    st.grcdAvailable = !g_grcdFailed.load(std::memory_order_acquire);
    st.sdActive = g_sdActive.load(std::memory_order_acquire);
    st.maxDurationSec = g_maxDurationSec.load(std::memory_order_relaxed);
    if (g_mutexInited) {
        mutexLock(&g_muxMutex);
        if (g_muxer.isOpen()) {
            st.sdWaitingKeyframe = !g_muxer.hasStarted();
            st.elapsedSec = static_cast<int>(g_muxer.elapsedMs() / 1000ULL);
            st.bytesWritten = g_muxer.bytesWritten();
            st.videoFrames = g_muxer.videoFrames();
        } else {
            st.bytesWritten = g_lastCompletedBytes;
        }
        std::snprintf(st.lastFileName, sizeof(st.lastFileName), "%s",
                      g_lastFileName);
        std::snprintf(st.lastError, sizeof(st.lastError), "%s", g_lastError);
        mutexUnlock(&g_muxMutex);
    }
    return st;
}

}  // namespace rr3
