#include "protocol.h"
#include "mmcss.h"
#include "spsc_queue.h"
#include "signaling_client.h"
#include "decoder/ffmpeg_d3d11va_decoder.h"
#include "decoder/frame_history.h"
#include "decoder/video_queue_policy.h"
#include "renderer/d3d11_renderer.h"
#include "audio/sdl_opus_player.h"
#include "input/input_handler.h"
#include "network/webrtc_client.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <rtc/rtc.hpp>
#include <iostream>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <cmath>
#include <windows.h>
#include "performance_log.h"
#include "connection_log.h"
#include "wlan_trace.h"

struct EncodedVideoPacket {
    std::vector<uint8_t> data;
    std::chrono::steady_clock::time_point queuedAt{};
    uint64_t captureTimestampUs{0};
    uint64_t assemblyIndex{0};
    uint64_t generation{0};
    bool startsGeneration{false};
    float frameIntervalMs{0.0f};
    float frameJitterMs{0.0f};
    WebRTCClient::NetworkMetrics networkMetrics;
};

struct FrameTiming {
    std::chrono::steady_clock::time_point arrival{};
    uint64_t generation{0};
    uint64_t assemblyIndex{0};
    uint32_t rtpTimestamp{0};
    WebRTCClient::RtpFrameMetrics rtp{};
    uint64_t nackTotal{0};
    uint64_t reorderedTotal{0};
    std::chrono::steady_clock::time_point decodeStart{};
    double queueAgeMs{};
    size_t queueDepth{};
    float frameSizeKb{};
    float intervalMs{};
    float jitterMs{};
    float bitrateMbps{};
    float lossRatePct{};
    uint64_t lostPackets{};
};

enum class VideoDecodeState { WaitingForIDR, Resetting, Decoding };
static constexpr uint64_t INITIAL_VIDEO_GENERATION = 1;

static void EnableHighDPI() {
    typedef BOOL(WINAPI* PFN_SetProcessDpiAwarenessContext)(HANDLE);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        auto setDpiAwareness = reinterpret_cast<PFN_SetProcessDpiAwarenessContext>(
            GetProcAddress(user32, "SetProcessDpiAwarenessContext")
        );
        if (setDpiAwareness) {
            setDpiAwareness(reinterpret_cast<HANDLE>(-4));
        }
    }
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
}

struct CursorShapeEventData {
    CursorShapeMessage shape;
    std::vector<uint8_t> pixels;
};

template <typename T>
class PendingSdlEvents {
public:
    void Push(Uint32 eventType, std::unique_ptr<T> data) {
        auto* payload = data.get();
        {
            std::lock_guard lock(mutex_);
            pending_.emplace(payload, std::move(data));
        }

        SDL_Event event{};
        event.type = eventType;
        event.user.data1 = payload;
        const int result = SDL_PushEvent(&event);
        if (result != 1) {
            Take(payload);
            if (result < 0 && !reportedFailure_.exchange(true, std::memory_order_relaxed)) {
                std::cerr << "[Client SDL] Failed to queue cursor update: " << SDL_GetError() << '\n';
            }
        } else {
            reportedFailure_.store(false, std::memory_order_relaxed);
        }
    }

    std::unique_ptr<T> Take(void* payload) {
        std::lock_guard lock(mutex_);
        auto entry = pending_.extract(static_cast<T*>(payload));
        return entry.empty() ? nullptr : std::move(entry.mapped());
    }

private:
    std::mutex mutex_;
    std::unordered_map<T*, std::unique_ptr<T>> pending_;
    std::atomic<bool> reportedFailure_{false};
};

class SdlRuntime {
public:
    SdlRuntime() = default;
    ~SdlRuntime() { SDL_Quit(); }
    SdlRuntime(const SdlRuntime&) = delete;
    SdlRuntime& operator=(const SdlRuntime&) = delete;
};

// Measure completed calls, including nested input sends. Never record the event payload.
struct UiCall {
    using Clock = std::chrono::steady_clock;
    const char* stage;
    Clock::time_point start{Clock::now()};
    ~UiCall() noexcept {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
        if (ms.count() >= 200) ConnectionLog::Event("ui_slow_ms", stage, ms.count());
    }
};

int main(int argc, char* argv[]) try {
    if (!ConnectionLog::Start("client_connection_")) std::cerr << "[Client] Cannot open connection log\n";
    ConnectionLog::Event("client_start");
    EnableHighDPI();
    rtc::InitLogger(rtc::LogLevel::Warning);

    std::string signalingUrl = "ws://192.168.1.13:8080";
    if (argc > 1) {
        signalingUrl = argv[1];
        if (signalingUrl.rfind("ws://", 0) != 0) {
            signalingUrl = "ws://" + signalingUrl;
        }
    }
    std::cout << "[Client] Connecting to signaling server: " << signalingUrl << std::endl;

    std::cout << "[Client] Initializing SDL..." << std::endl;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO) < 0) {
        std::cerr << "[Client ERROR] SDL_Init failed" << std::endl;
        return -1;
    }
    const SdlRuntime sdl;

    SDL_DisplayMode dm = {};
    uint32_t screenWidth = 1920;
    uint32_t screenHeight = 1080;
    uint32_t screenRefreshRate = 60;

    if (SDL_GetCurrentDisplayMode(0, &dm) == 0) {
        if (dm.w > 0 && dm.h > 0) {
            screenWidth = static_cast<uint32_t>(dm.w);
            screenHeight = static_cast<uint32_t>(dm.h);
        }
        if (dm.refresh_rate > 0) {
            screenRefreshRate = static_cast<uint32_t>(dm.refresh_rate);
        }
    }
    std::cout << "[Client] Detected display: " << screenWidth << "x" << screenHeight
              << " @" << screenRefreshRate << "Hz" << std::endl;

    Uint32 cursorShapeEventId = SDL_RegisterEvents(2);
    if (cursorShapeEventId == static_cast<Uint32>(-1)) {
        std::cerr << "[Client ERROR] SDL_RegisterEvents failed" << std::endl;
        return -1;
    }
    Uint32 cursorPositionEventId = cursorShapeEventId + 1;
    PendingSdlEvents<CursorShapeEventData> cursorShapes;
    PendingSdlEvents<CursorPositionMessage> cursorPositions;

    uint32_t windowWidth = screenWidth;
    uint32_t windowHeight = screenHeight;

    auto* window = SDL_CreateWindow(
        "Eidolon Stream Client",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        static_cast<int>(windowWidth),
        static_cast<int>(windowHeight),
        SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI
    );

    if (!window) {
        std::cerr << "[Client ERROR] SDL_CreateWindow failed" << std::endl;
        return -1;
    }
    const std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> windowOwner(window, SDL_DestroyWindow);

    SDL_SysWMinfo wmInfo{};
    SDL_VERSION(&wmInfo.version);
    if (SDL_GetWindowWMInfo(window, &wmInfo) != SDL_TRUE) {
        std::cerr << "[Client SDL] SDL_GetWindowWMInfo failed: " << SDL_GetError() << '\n';
        return -1;
    }
    if (wmInfo.subsystem != SDL_SYSWM_WINDOWS || !wmInfo.info.win.window) {
        std::cerr << "[Client SDL] No Windows window handle\n";
        return -1;
    }
    HWND hwnd = wmInfo.info.win.window;

    RECT clientRect = {};
    if (!GetClientRect(hwnd, &clientRect)) {
        const auto error = GetLastError();
        std::cerr << "[Client ERROR] GetClientRect failed: " << error << '\n';
        return -1;
    }
    if (clientRect.right <= clientRect.left || clientRect.bottom <= clientRect.top) {
        std::cerr << "[Client ERROR] Window has no drawable area\n";
        return -1;
    }
    windowWidth = clientRect.right - clientRect.left;
    windowHeight = clientRect.bottom - clientRect.top;

    D3D11Renderer renderer;
    if (!renderer.Initialize(hwnd, windowWidth, windowHeight)) {
        std::cerr << "[Client ERROR] Renderer Init Failed" << std::endl;
        return -1;
    }

    FFmpegD3D11VADecoder decoder;
    if (!decoder.Initialize(renderer.GetDevice(), renderer.GetContext())) {
        std::cerr << "[Client ERROR] Decoder Init Failed" << std::endl;
        return -1;
    }

    SDLOpusPlayer audioPlayer;
    if (!audioPlayer.Initialize()) {
        std::cerr << "[Client WARNING] Audio Player Init Failed" << std::endl;
    }

    InputHandler inputHandler;
    inputHandler.Initialize(window);
    inputHandler.SetWindowSize(windowWidth, windowHeight);

    WebRTCClient client;
    if (!client.Initialize()) {
        std::cerr << "[Client ERROR] WebRTC Init Failed" << std::endl;
        return -1;
    }

    ClientConfigMessage clientConfig;
    clientConfig.width = screenWidth;
    clientConfig.height = screenHeight;
    clientConfig.refreshRate = screenRefreshRate;
    clientConfig.maxBitrateKbps = 50000;
    client.SendClientConfig(clientConfig);

    PerformanceMetrics metrics;
    metrics.clientWidth = windowWidth;
    metrics.clientHeight = windowHeight;

    std::atomic<bool> isLogging{false};
    std::mutex logMutex;
    std::ofstream logFile;
    std::chrono::steady_clock::time_point recordingStart{};
    std::ofstream markers;
    std::ofstream traceFile;
    WlanTrace wlanTrace;
    std::string markerPrefix;
    bool markerKeyDown = false;
    uint64_t loggedFrameIndex = 0;

    std::atomic<uint64_t> clientAssembledFrames{0};
    std::atomic<uint64_t> clientQueuePushFails{0};
    std::atomic<uint64_t> clientDecodedFrames{0};
    std::atomic<uint64_t> clientRenderedFrames{0};
    std::atomic<uint64_t> lastNetFrameReceiveMs{0};
    std::atomic<uint64_t> lastDecoderOutputMs{0};
    std::atomic<uint64_t> lastRenderOutputMs{0};
    std::atomic<bool> renderFailed{false};
    std::atomic<uint64_t> recoveryGeneration{INITIAL_VIDEO_GENERATION};
    std::atomic<uint64_t> abandonedVideoGeneration{0};
    FrameHistory<FrameTiming, 64> history;
    FrameTiming submitted{};
    SPSCQueue<EncodedVideoPacket, VIDEO_QUEUE_DEPTH_LIMIT> videoQueue;
    VideoCatchUp catchUp;
    bool presentationSlotReady = false;
    std::chrono::steady_clock::time_point lastLoggedPresent{};
    FrameTiming lastLoggedTiming{};
    uint64_t depthSkips = 0;
    uint64_t deepQueuePops = 0;
    uint64_t expiredBeforeDecode = 0;
    uint64_t expiredBeforePresent = 0;
    uint64_t waitTimeouts = 0;
    uint64_t decoderResets = 0;
    uint32_t presentedFrames = 0;

    decoder.SetFrameCallback([&](const DecodedFrame& frame) {
        if (renderFailed.load(std::memory_order_relaxed)) return;
        const auto generation = recoveryGeneration.load(std::memory_order_acquire);
        if (submitted.generation != generation) return;
        const auto* matched = history.Find(frame.frameId, generation);
        if (!matched && frame.frameId != AV_NOPTS_VALUE) return;
        const auto& activeTiming = matched ? *matched : submitted;
        const auto queuedAt = activeTiming.arrival;
        const auto presentationDeadline = queuedAt + VIDEO_QUEUE_AGE_LIMIT;
        clientDecodedFrames.fetch_add(1, std::memory_order_relaxed);
        lastDecoderOutputMs.store(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()), std::memory_order_relaxed);
        if (catchUp.ShouldSkipPresent(videoQueue.Size(), std::chrono::steady_clock::now())) {
            ++depthSkips;
            return;
        }
        const auto decodeEndTime = std::chrono::steady_clock::now();
        metrics.decodeTimeMs = std::chrono::duration<float, std::milli>(decodeEndTime - activeTiming.decodeStart).count();
        metrics.frameSizeKb = activeTiming.frameSizeKb;
        metrics.videoQueueSize = activeTiming.queueDepth;
        metrics.frameIntervalMs = activeTiming.intervalMs;
        metrics.frameJitterMs = activeTiming.jitterMs;
        metrics.bitrateMbps = activeTiming.bitrateMbps;
        metrics.lossRatePct = activeTiming.lossRatePct;
        metrics.lostPacketsTotal = activeTiming.lostPackets;

        metrics.hostWidth = frame.width;
        metrics.hostHeight = frame.height;

        const auto beforeWait = std::chrono::steady_clock::now();
        if (beforeWait >= presentationDeadline) {
            ++expiredBeforePresent;
            return;
        }
        metrics.waitLatencyMs = 0.0f;
        if (!presentationSlotReady) {
            const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                presentationDeadline - beforeWait).count();
            const HRESULT waitStatus = renderer.WaitForFrameLatency(static_cast<DWORD>(waitMs));
            if (FAILED(waitStatus)) {
                std::cerr << "[Client D3D11] Frame latency wait failed: " << waitStatus << '\n';
                renderFailed.store(true, std::memory_order_relaxed);
                return;
            }
            if (waitStatus != S_OK) {
                if (waitStatus == S_FALSE) ++waitTimeouts;
                return;
            }
            presentationSlotReady = true;
            const auto afterWait = std::chrono::steady_clock::now();
            metrics.waitLatencyMs = std::chrono::duration<float, std::milli>(afterWait - beforeWait).count();
            if (afterWait >= presentationDeadline) {
                ++expiredBeforePresent;
                return;
            }
            if (generation != recoveryGeneration.load(std::memory_order_acquire)) return;
        }

        auto t0 = std::chrono::high_resolution_clock::now();
        presentationSlotReady = false;
        const HRESULT status = renderer.RenderFrame(frame, metrics);
        auto t1 = std::chrono::high_resolution_clock::now();
        metrics.renderTimeMs = std::chrono::duration<float, std::milli>(t1 - t0).count();
        if (FAILED(status)) {
            renderFailed.store(true, std::memory_order_relaxed);
            return;
        }
        if (status != S_OK) return;

        catchUp = {};
        ++presentedFrames;
        clientRenderedFrames.fetch_add(1, std::memory_order_relaxed);
        const auto presentedAt = std::chrono::steady_clock::now();
        const auto presentedMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            presentedAt.time_since_epoch()).count());
        const auto previousMs = lastRenderOutputMs.load(std::memory_order_relaxed);
        lastRenderOutputMs.store(presentedMs, std::memory_order_relaxed);
        if (!previousMs) ConnectionLog::Event("first_present");
        else if (presentedMs - previousMs >= 300) ConnectionLog::Event("present_gap_ms", presentedMs - previousMs);

        if (isLogging.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(logMutex);
            if (logFile.is_open() && presentedAt >= recordingStart) {
                const double intervalMs = loggedFrameIndex == 0 ? 0.0 :
                    std::chrono::duration<double, std::milli>(presentedAt - lastLoggedPresent).count();
                const uint32_t ticks = activeTiming.rtpTimestamp - lastLoggedTiming.rtpTimestamp;
                const bool comparable = matched && loggedFrameIndex != 0 && lastLoggedTiming.assemblyIndex != 0 &&
                    activeTiming.generation == lastLoggedTiming.generation &&
                    activeTiming.assemblyIndex > lastLoggedTiming.assemblyIndex &&
                    ticks != 0 && ticks < 0x80000000u;
                const double hostIntervalMs = comparable ? ticks / 90.0 : 0.0;
                const double arrivalIntervalMs = comparable ?
                    std::chrono::duration<double, std::milli>(activeTiming.arrival - lastLoggedTiming.arrival).count() : 0.0;
                using Milliseconds = std::chrono::duration<double, std::milli>;
                const auto& rtp = activeTiming.rtp;
                const double firstPacketIntervalMs = comparable ?
                    Milliseconds(rtp.firstPacket - lastLoggedTiming.rtp.firstPacket).count() : 0.0;
                const double lastPacketIntervalMs = comparable ?
                    Milliseconds(rtp.lastPacket - lastLoggedTiming.rtp.lastPacket).count() : 0.0;
                lastLoggedTiming = matched ? activeTiming : FrameTiming{};
                lastLoggedPresent = presentedAt;
                loggedFrameIndex++;
                logFile << loggedFrameIndex << ","
                        << metrics.fps << ","
                        << metrics.bitrateMbps << ","
                        << metrics.frameSizeKb << ","
                        << metrics.lossRatePct << ","
                        << metrics.lostPacketsTotal << ","
                        << metrics.frameIntervalMs << ","
                        << metrics.frameJitterMs << ","
                        << metrics.waitLatencyMs << ","
                        << metrics.decodeTimeMs << ","
                        << metrics.bltTimeMs << ","
                        << metrics.presentTimeMs << ","
                        << metrics.renderTimeMs << ","
                        << metrics.videoQueueSize << ","
                        << intervalMs << ","
                        << activeTiming.queueAgeMs << ","
                        << std::chrono::duration<double, std::milli>(presentedAt - queuedAt).count() << ","
                        << depthSkips << ","
                        << expiredBeforeDecode << ","
                        << expiredBeforePresent << ","
                        << waitTimeouts << ","
                        << clientQueuePushFails.load(std::memory_order_relaxed) << ","
                        << decoderResets << ","
                        << generation << ","
                        << hostIntervalMs << ","
                        << arrivalIntervalMs << ","
                        << arrivalIntervalMs - hostIntervalMs << ","
                        << lastLoggedTiming.rtpTimestamp << ","
                        << lastLoggedTiming.assemblyIndex << ","
                        << firstPacketIntervalMs << ","
                        << lastPacketIntervalMs << ","
                        << Milliseconds(rtp.lastPacket - rtp.firstPacket).count() << ","
                        << rtp.maxPacketGapMs << ","
                        << rtp.reorderWaitMs << ","
                        << rtp.packetCount << ","
                        << activeTiming.nackTotal << ","
                        << activeTiming.reorderedTotal << "," << (matched ? 1 : 0) << ","
                        << (matched ? int(rtp.firstArrival.sequence) : -1) << ","
                        << (matched ? rtp.firstArrival.previousSequence : -1) << ","
                        << (matched ? rtp.firstArrival.previousCallbackMs : -1) << ","
                        << (matched ? rtp.firstArrival.idleMs : -1) << ","
                        << std::chrono::duration_cast<std::chrono::microseconds>(presentedAt - recordingStart).count()
                        << "," << deepQueuePops
                        << "\n";
            }
        }
    });

    HANDLE videoEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!videoEvent) {
        std::cerr << "[Client ERROR] CreateEventW failed: " << GetLastError() << std::endl;
        return -1;
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> videoEventOwner(videoEvent, CloseHandle);
    std::atomic<bool> renderRunning{true};
    std::atomic<bool> pendingResize{false};
    std::atomic<bool> toggleHudRequested{false};
    std::atomic<uint32_t> targetWidth{windowWidth};
    std::atomic<uint32_t> targetHeight{windowHeight};

    const float targetIntervalMs = 1000.0f / static_cast<float>(screenRefreshRate > 0 ? screenRefreshRate : 60);

    auto signalVideo = [&]() noexcept {
        if (SetEvent(videoEvent)) return;
        const DWORD error = GetLastError();
        if (!renderFailed.exchange(true, std::memory_order_relaxed)) {
            std::cerr << "[Client ERROR] SetEvent(videoEvent) failed: " << error << '\n';
        }
    };
    auto requestDecoderReset = [&]() {
        recoveryGeneration.fetch_add(1, std::memory_order_release);
        signalVideo();
    };
    SignalingClient signaling(signalingUrl, "client");
    std::thread renderThread;
    auto stopRuntime = [&](WebRTCClient* activeClient) noexcept {
        inputHandler.SetInputCallback({});
        signaling.Disconnect();
        activeClient->Shutdown();

        renderRunning.store(false, std::memory_order_relaxed);
        signalVideo();
        if (renderThread.joinable()) {
            renderThread.join();
        }

        SDL_FlushEvents(cursorShapeEventId, cursorPositionEventId);
    };
    const std::unique_ptr<WebRTCClient, decltype(stopRuntime)> runtimeScope(&client, stopRuntime);

    auto renderVideo = [&]() {
        MMCSSScopedTask mmcss(L"Games");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

        auto lastFpsTime = std::chrono::steady_clock::now();
        uint64_t decoderGeneration = INITIAL_VIDEO_GENERATION;
        auto decoderState = VideoDecodeState::WaitingForIDR;
        auto applyPendingReset = [&]() {
            const auto requested = recoveryGeneration.load(std::memory_order_acquire);
            if (decoderGeneration != requested) {
                decoderState = VideoDecodeState::Resetting;
            }
            if (decoderState == VideoDecodeState::Resetting) {
                if (!decoder.Flush()) {
                    std::cerr << "[Client ERROR] Decoder reset failed\n";
                    renderFailed.store(true, std::memory_order_relaxed);
                    return false;
                }
                ++decoderResets;
                decoderGeneration = requested;
                decoderState = VideoDecodeState::WaitingForIDR;
                catchUp = {};
            }
            return true;
        };

        while (renderRunning.load(std::memory_order_relaxed) && !renderFailed.load(std::memory_order_relaxed)) {
            if (!applyPendingReset()) break;
            if (pendingResize.exchange(false)) {
                uint32_t w = targetWidth.load();
                uint32_t h = targetHeight.load();
                if (w != 0 && h != 0 && (w != metrics.clientWidth || h != metrics.clientHeight)) {
                    presentationSlotReady = false;
                }
                if (!renderer.Resize(w, h)) {
                    renderFailed.store(true, std::memory_order_relaxed);
                    break;
                }
                metrics.clientWidth = w;
                metrics.clientHeight = h;
            }

            if (toggleHudRequested.exchange(false)) {
                renderer.ToggleHUD();
            }

            while (videoQueue.Empty() && renderRunning.load(std::memory_order_relaxed) &&
                   !renderFailed.load(std::memory_order_relaxed) &&
                   decoderGeneration == recoveryGeneration.load(std::memory_order_acquire)) {
            DWORD waitRes = WaitForSingleObject(videoEvent, 16);
            if (waitRes != WAIT_OBJECT_0 && waitRes != WAIT_TIMEOUT) {
                const DWORD error = waitRes == WAIT_FAILED ? GetLastError() : ERROR_GEN_FAILURE;
                std::cerr << "[Client ERROR] Wait for video event failed: " << error << '\n';
                renderFailed.store(true, std::memory_order_relaxed);
                break;
            }
            if (waitRes == WAIT_TIMEOUT && client.IsConnected()) {
                auto nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                uint64_t lastNet = lastNetFrameReceiveMs.load(std::memory_order_relaxed);
                if (lastNet > 0 && nowMs > lastNet && (nowMs - lastNet) >= 500) {
                    static auto lastNetAlert = std::chrono::steady_clock::now();
                    auto nowAlert = std::chrono::steady_clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(nowAlert - lastNetAlert).count() >= 1000) {
                        std::cerr << "[Client ANOMALY] Network stall: no video packets for "
                                  << (nowMs - lastNet) << " ms | Assembled: "
                                  << clientAssembledFrames.load(std::memory_order_relaxed) << std::endl;
                        ConnectionLog::Event("network_idle_ms", nowMs - lastNet);
                        lastNetAlert = nowAlert;
                    }
                }
            }

            if (pendingResize.load(std::memory_order_relaxed) || toggleHudRequested.load(std::memory_order_relaxed)) {
                break;
            }
        }

        if (!renderRunning.load(std::memory_order_relaxed) || renderFailed.load(std::memory_order_relaxed)) {
            break;
        }

        if (videoQueue.Empty()) {
            continue;
        }

        EncodedVideoPacket pkt;
        if (videoQueue.Pop(pkt)) {
            if (videoQueue.Size() >= VIDEO_QUEUE_NORMAL_DEPTH) ++deepQueuePops;
            if (!applyPendingReset()) break;
            if (pkt.generation != decoderGeneration ||
                pkt.generation == abandonedVideoGeneration.load(std::memory_order_relaxed) ||
                (decoderState == VideoDecodeState::WaitingForIDR && !pkt.startsGeneration)) {
                continue;
            }

            if (!renderRunning.load(std::memory_order_relaxed)) {
                break;
            }
            if (pkt.generation != recoveryGeneration.load(std::memory_order_acquire)) {
                continue;
            }
            const auto dequeuedAt = std::chrono::steady_clock::now();
            if (dequeuedAt >= pkt.queuedAt + VIDEO_QUEUE_AGE_LIMIT) {
                ++expiredBeforeDecode;
                abandonedVideoGeneration.store(decoderGeneration, std::memory_order_release);
                continue;
            }
            submitted = {pkt.queuedAt, pkt.generation, pkt.assemblyIndex,
                         static_cast<uint32_t>((pkt.captureTimestampUs * 9 + 99) / 100),
                         pkt.networkMetrics.rtp, pkt.networkMetrics.nackTotal, pkt.networkMetrics.reorderedTotal,
                         dequeuedAt, std::chrono::duration<double, std::milli>(dequeuedAt - pkt.queuedAt).count(),
                         videoQueue.Size(), static_cast<float>(pkt.data.size() - AV_INPUT_BUFFER_PADDING_SIZE) / 1024.0f,
                         pkt.frameIntervalMs, pkt.frameJitterMs, pkt.networkMetrics.bitrateMbps,
                         pkt.networkMetrics.lossRatePct, pkt.networkMetrics.lostPacketsTotal};
            history.Store(submitted);
            const auto decodeStatus = decoder.Decode(pkt.data, static_cast<int64_t>(pkt.assemblyIndex), true);
            if (decodeStatus == DecodeStatus::Failed) {
                renderFailed.store(true, std::memory_order_relaxed);
                break;
            }
            if (decodeStatus == DecodeStatus::Rejected) {
                abandonedVideoGeneration.store(decoderGeneration, std::memory_order_release);
            } else {
                decoderState = VideoDecodeState::Decoding;
            }
        } else {
            auto nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
            uint64_t lastDec = lastDecoderOutputMs.load(std::memory_order_relaxed);
            if (lastDec > 0 && nowMs > lastDec && (nowMs - lastDec) >= 500) {
                static auto lastDecAlert = std::chrono::steady_clock::now();
                auto nowAlert = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(nowAlert - lastDecAlert).count() >= 1000) {
                    std::cerr << "[Client ANOMALY] Decoder/Render stall | QSize: " << videoQueue.Size()
                              << " | QPushFail: " << clientQueuePushFails.load(std::memory_order_relaxed)
                              << " | Decoded: " << clientDecodedFrames.load(std::memory_order_relaxed)
                              << " | Rendered: " << clientRenderedFrames.load(std::memory_order_relaxed) << std::endl;
                    ConnectionLog::Event("decoder_idle_ms", nowMs - lastDec);
                    lastDecAlert = nowAlert;
                }
            }
        }

            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastFpsTime).count();
            if (elapsed >= 1000) {
                metrics.fps = (presentedFrames * 1000.0f) / static_cast<float>(elapsed);
                presentedFrames = 0;
                lastFpsTime = now;
            }
        }
    };
    renderThread = std::thread([renderVideo, &renderFailed] {
        try {
            renderVideo();
        } catch (const std::exception& error) {
            std::cerr << "[Client ERROR] Video worker failed: " << error.what() << '\n';
            renderFailed.store(true, std::memory_order_relaxed);
        }
    });

    inputHandler.SetInputCallback([&](const uint8_t* data, size_t size) {
        const UiCall timer{"input_send"};
        client.SendInputData(data, size);
    });

    client.SetDecoderResetCallback(requestDecoderReset);

    client.SetVideoCallback([&, lastPacketReceiveTime = std::chrono::steady_clock::time_point{},
                             lastFrameGeneration = uint64_t{0}](std::span<const uint8_t> data, uint64_t timestampUs,
                                 const WebRTCClient::NetworkMetrics& networkMetrics, bool startsGeneration) mutable {
        using VideoSubmission = WebRTCClient::VideoSubmission;
        const auto generation = recoveryGeneration.load(std::memory_order_acquire);
        if (data.empty() || data.size() > ProtocolLimits::VIDEO_FRAME_BYTES ||
            generation == abandonedVideoGeneration.load(std::memory_order_acquire)) {
            return VideoSubmission::Rejected;
        }
        auto now = std::chrono::steady_clock::now();
        const auto assemblyIndex = clientAssembledFrames.fetch_add(1, std::memory_order_relaxed) + 1;
        lastNetFrameReceiveMs.store(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()).count()), std::memory_order_relaxed);

        if (videoQueue.Size() >= VIDEO_QUEUE_DEPTH_LIMIT) {
            clientQueuePushFails.fetch_add(1, std::memory_order_relaxed);
            return VideoSubmission::QueueFull;
        }

        EncodedVideoPacket pkt;
        pkt.queuedAt = now;
        pkt.generation = generation;
        pkt.startsGeneration = startsGeneration;
        if (lastPacketReceiveTime != std::chrono::steady_clock::time_point{} &&
            lastFrameGeneration == pkt.generation) {
            pkt.frameIntervalMs = std::chrono::duration<float, std::milli>(now - lastPacketReceiveTime).count();
            pkt.frameJitterMs = std::abs(pkt.frameIntervalMs - targetIntervalMs);
            if (pkt.frameIntervalMs >= 300.0f) ConnectionLog::Event("arrival_gap_ms", pkt.frameIntervalMs);
        }
        lastPacketReceiveTime = now;
        lastFrameGeneration = pkt.generation;
        pkt.networkMetrics = networkMetrics;
        pkt.data.reserve(data.size() + AV_INPUT_BUFFER_PADDING_SIZE);
        pkt.data.assign(data.begin(), data.end());
        pkt.data.resize(data.size() + AV_INPUT_BUFFER_PADDING_SIZE, 0);
        pkt.captureTimestampUs = timestampUs;
        pkt.assemblyIndex = assemblyIndex;
        if (videoQueue.Push(std::move(pkt))) {
            signalVideo();
            return VideoSubmission::Queued;
        }
        clientQueuePushFails.fetch_add(1, std::memory_order_relaxed);
        return VideoSubmission::QueueFull;
    });

    client.SetAudioResetCallback([&audioPlayer] { audioPlayer.ResetStream(); });
    client.SetAudioCallback([&](const uint8_t* data, size_t size) {
        const auto at = std::chrono::steady_clock::now();
        SDLOpusPlayer::QueueSample sample;
        const bool ok = audioPlayer.DecodeAndPlay(data, size, sample);
        client.trace.RecordAudio(at, sample.beforeMs, sample.cleared, ok);
    });

    client.SetCursorShapeCallback([&cursorShapes, cursorShapeEventId](const CursorShapeMessage& shape, const uint8_t* data) {
        auto eventData = std::make_unique<CursorShapeEventData>();
        eventData->shape = shape;
        eventData->pixels.assign(data, data + shape.dataSize);
        cursorShapes.Push(cursorShapeEventId, std::move(eventData));
    });
    client.SetCursorPositionCallback([&cursorPositions, cursorPositionEventId](const CursorPositionMessage& pos) {
        cursorPositions.Push(cursorPositionEventId, std::make_unique<CursorPositionMessage>(pos));
    });

    signaling.SetOnMessageCallback([&](const std::string& msg) { client.ProcessSignalingMessage(msg); });
    signaling.SetOnDisconnectCallback([&] { client.OnSignalingDisconnected(); });
    client.SetSignalingSender([&](const std::string& msg) { signaling.SendText(msg); });
    signaling.Connect();

    auto stopTrace = [&] {
        wlanTrace.Stop();
        if (!traceFile.is_open()) return;
        client.trace.Drain(traceFile, std::chrono::steady_clock::now(), true);
        traceFile.close();
        if (!traceFile) std::cerr << "[Client] Incomplete stream trace\n";
    };
    bool running = true;
    SDL_Event event;
    auto nextHeartbeat = std::chrono::steady_clock::now();
    auto poll = [&] {
        const UiCall timer{"sdl_poll"};
        return SDL_PollEvent(&event);
    };
    auto processInput = [&] {
        const UiCall timer{"input_handler"};
        inputHandler.ProcessEvent(event);
    };
    ConnectionLog::Event("ui_ready");

    while (running && !renderFailed.load(std::memory_order_relaxed)) {
        // Tie liveness to the thread that processes key-up and button-up events.
        const auto inputTime = std::chrono::steady_clock::now();
        const auto received = clientAssembledFrames.load(std::memory_order_relaxed);
        const auto decoded = clientDecodedFrames.load(std::memory_order_relaxed);
        const auto rendered = clientRenderedFrames.load(std::memory_order_relaxed);
        if (client.TakeInputReset()) {
            inputHandler.ForgetPressedInputs();
            nextHeartbeat = inputTime;
        }
        if (inputTime >= nextHeartbeat) {
            const UiCall timer{"heartbeat"};
            client.SendInputHeartbeat();
            nextHeartbeat = inputTime + std::chrono::milliseconds(250);
        }
        {
            const UiCall timer{"audio_retry"};
            audioPlayer.RetryOutput(inputTime);
        }
        while (!renderFailed.load(std::memory_order_relaxed) && poll()) {
            const UiCall dispatch{"dispatch"};
            if (event.type == cursorShapeEventId) {
                const UiCall timer{"cursor_shape"};
                auto eventData = cursorShapes.Take(event.user.data1);
                if (eventData) {
                    inputHandler.UpdateCursorShape(eventData->shape, eventData->pixels.data());
                }
            } else if (event.type == cursorPositionEventId) {
                const UiCall timer{"cursor_mode"};
                auto posData = cursorPositions.Take(event.user.data1);
                if (posData) {
                    inputHandler.UpdateCursorPosition(*posData);
                }
            } else if (event.type == SDL_QUIT) {
                running = false;
                break;
            } else if (event.type == SDL_KEYUP && event.key.keysym.scancode == SDL_SCANCODE_F8 && markerKeyDown) {
                markerKeyDown = false;
            } else if (event.type == SDL_KEYDOWN && event.key.keysym.scancode == SDL_SCANCODE_F8 &&
                       ((markerKeyDown && event.key.repeat) || (isLogging.load() && !event.key.repeat))) {
                if (event.key.repeat) continue;
                markerKeyDown = true;
                const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - recordingStart).count();
                if (!markers.is_open()) {
                    const auto path = OpenPerformanceLog(markers, markerPrefix.c_str());
                    if (path.empty()) {
                        std::cerr << "[Client] Cannot create marker log\n";
                        continue;
                    }
                    markers << "elapsed_us\n";
                    std::cout << "[Client] Markers in " << path << '\n';
                }
                markers << elapsed << std::endl;
                if (!markers) std::cerr << "[Client] Cannot save marker\n";
                else std::cout << "[Client] Marked at " << elapsed / 1000 << " ms\n";
            } else if (event.type == SDL_KEYDOWN) {
                const auto key = event.key.keysym.scancode;
                if (event.key.keysym.scancode == SDL_SCANCODE_F8) markerKeyDown = false;
                bool isCtrl = (SDL_GetModState() & KMOD_CTRL) != 0;
                bool isShift = (SDL_GetModState() & KMOD_SHIFT) != 0;

                if (isCtrl && isShift && event.key.keysym.scancode == SDL_SCANCODE_H) {
                    toggleHudRequested.store(true);
                    signalVideo();
                } else if (isCtrl && isShift && key == SDL_SCANCODE_L) {
                    if (event.key.repeat) continue;
                    if (!isLogging.load()) {
                        std::lock_guard<std::mutex> lock(logMutex);
                        const auto path = OpenPerformanceLog(logFile, "perf_log");
                        if (!path.empty()) {
                            logFile << "frame_index,fps,bitrate_mbps,frame_kb,loss_pct,lost_total,interval_ms,jitter_ms,wait_ms,decode_ms,blt_ms,present_ms,render_ms,queue_size,"
                                       "present_interval_ms,queue_age_ms,age_at_present_ms,depth_skips_total,expired_before_decode_total,"
                                       "expired_before_present_total,wait_timeouts_total,queue_rejects_total,decoder_resets_total,generation,"
                                       "host_interval_ms,arrival_interval_ms,delivery_delta_ms,rtp_timestamp,assembly_index,"
                                       "first_packet_interval_ms,last_packet_interval_ms,assembly_span_ms,max_packet_gap_ms,"
                                       "reorder_wait_ms,rtp_packet_count,nack_total,reordered_total,timing_valid,"
                                       "first_recv_seq,prev_recv_seq,prev_callback_ms,callback_idle_ms,elapsed_us,deep_queue_pops_total\n";
                            markerPrefix = "marks_" + path.substr(0, path.size() - 4);
                            recordingStart = std::chrono::steady_clock::now();
                            wlanTrace.Start(path, recordingStart);
                            const auto prefix = "trace_" + path.substr(0, path.size() - 4);
                            const auto tracePath = OpenPerformanceLog(traceFile, prefix.c_str());
                            if (!tracePath.empty()) {
                                client.trace.Start(traceFile, recordingStart);
                                std::cout << "[Client] Stream trace in " << tracePath << '\n';
                            } else {
                                std::cerr << "[Client] Cannot create stream trace\n";
                            }
                            loggedFrameIndex = 0;
                            isLogging.store(true);
                            std::cout << "[Client] Started CSV logging to " << path << " (F8 marks a stutter)" << std::endl;
                        } else {
                            std::cerr << "[Client] Cannot create new CSV log\n";
                        }
                    } else {
                        isLogging.store(false);
                        stopTrace();
                        if (markers.is_open()) markers.close();
                        std::lock_guard<std::mutex> lock(logMutex);
                        if (logFile.is_open()) {
                            logFile.close();
                            std::cout << "[Client] Stopped CSV logging" << std::endl;
                        }
                    }
                } else {
                    processInput();
                }
            } else if (event.type == SDL_AUDIODEVICEADDED && event.adevice.iscapture == 0) {
                const UiCall timer{"audio_open"};
                audioPlayer.TryOpenDevice();
            } else if (event.type == SDL_AUDIODEVICEREMOVED && event.adevice.iscapture == 0) {
                const UiCall timer{"audio_remove"};
                audioPlayer.OnOutputRemoved(event.adevice.which);
            } else if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_RESIZED) {
                RECT curRect = {};
                if (!GetClientRect(hwnd, &curRect)) {
                    std::cerr << "[Client ERROR] GetClientRect failed during resize: " << GetLastError() << '\n';
                    continue;
                }
                if (curRect.right <= curRect.left || curRect.bottom <= curRect.top) continue;
                const auto w = static_cast<uint32_t>(curRect.right - curRect.left);
                const auto h = static_cast<uint32_t>(curRect.bottom - curRect.top);
                inputHandler.SetWindowSize(w, h);
                targetWidth.store(w);
                targetHeight.store(h);
                pendingResize.store(true);
                signalVideo();
            } else {
                processInput();
            }
        }
        if (traceFile.is_open()) client.trace.Drain(traceFile, std::chrono::steady_clock::now());
        SDL_Delay(1);
        const auto loopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - inputTime).count();
        if (loopMs >= 200) {
            ConnectionLog::Event("ui_loop_ms", loopMs,
                "assembled", clientAssembledFrames.load(std::memory_order_relaxed) - received,
                "decoded", clientDecodedFrames.load(std::memory_order_relaxed) - decoded,
                "presented", clientRenderedFrames.load(std::memory_order_relaxed) - rendered);
        }
    }
    ConnectionLog::Event("ui_exit");
    stopTrace();

    return renderFailed.load(std::memory_order_relaxed) ? -1 : 0;
} catch (const std::exception& error) {
    std::cerr << "[Client FATAL] " << error.what() << std::endl;
    return -1;
}
