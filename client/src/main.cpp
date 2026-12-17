#include "protocol.h"
#include "rtc_send.h"
#include "mmcss.h"
#include "spsc_queue.h"
#include "signaling_message.h"
#include "decoder/ffmpeg_d3d11va_decoder.h"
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
};

enum class VideoDecodeState { WaitingForIDR, Resetting, Decoding };
static constexpr uint64_t INITIAL_VIDEO_GENERATION = 1;
static constexpr size_t VIDEO_QUEUE_DEPTH_LIMIT = 12;
static constexpr size_t VIDEO_QUEUE_CATCH_UP_DEPTH = 2;
static constexpr auto VIDEO_CATCH_UP_BUDGET = std::chrono::milliseconds(8);
static constexpr auto VIDEO_QUEUE_AGE_LIMIT = std::chrono::milliseconds(50);

struct VideoCatchUp {
    size_t skipped = 0;
    std::chrono::steady_clock::time_point deadline{};

    bool ShouldSkipPresent(size_t pending, std::chrono::steady_clock::time_point now) {
        if (pending == 0) return false;
        if (skipped == 0) {
            if (pending < VIDEO_QUEUE_CATCH_UP_DEPTH) return false;
            deadline = now + VIDEO_CATCH_UP_BUDGET;
        }
        if (now >= deadline || skipped >= VIDEO_QUEUE_DEPTH_LIMIT - 1) return false;
        ++skipped;
        return true;
    }
};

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

int main(int argc, char* argv[]) try {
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
    uint64_t activeDecodeGeneration = 0;
    SPSCQueue<EncodedVideoPacket, VIDEO_QUEUE_DEPTH_LIMIT> videoQueue;
    VideoCatchUp catchUp;
    bool presentationSlotReady = false;
    std::chrono::steady_clock::time_point presentationDeadline{};
    std::chrono::steady_clock::time_point queuedAt{};
    std::chrono::steady_clock::time_point lastLoggedPresent{};
    FrameTiming activeTiming{};
    FrameTiming lastLoggedTiming{};
    double queueAgeMs = 0.0;
    uint64_t depthSkips = 0;
    uint64_t expiredBeforeDecode = 0;
    uint64_t expiredBeforePresent = 0;
    uint64_t waitTimeouts = 0;
    uint64_t decoderResets = 0;
    uint32_t presentedFrames = 0;

    std::chrono::high_resolution_clock::time_point decodeStartTime;
    decoder.SetFrameCallback([&](const DecodedFrame& frame) {
        if (renderFailed.load(std::memory_order_relaxed)) return;
        if (activeDecodeGeneration != recoveryGeneration.load(std::memory_order_acquire)) return;
        clientDecodedFrames.fetch_add(1, std::memory_order_relaxed);
        lastDecoderOutputMs.store(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()), std::memory_order_relaxed);
        if (catchUp.ShouldSkipPresent(videoQueue.Size(), std::chrono::steady_clock::now())) {
            ++depthSkips;
            return;
        }
        auto decodeEndTime = std::chrono::high_resolution_clock::now();
        metrics.decodeTimeMs = std::chrono::duration<float, std::milli>(decodeEndTime - decodeStartTime).count();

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
            if (activeDecodeGeneration != recoveryGeneration.load(std::memory_order_acquire)) return;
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
        lastRenderOutputMs.store(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            presentedAt.time_since_epoch()).count()), std::memory_order_relaxed);

        if (isLogging.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(logMutex);
            if (logFile.is_open()) {
                const double intervalMs = loggedFrameIndex == 0 ? 0.0 :
                    std::chrono::duration<double, std::milli>(presentedAt - lastLoggedPresent).count();
                const uint32_t ticks = activeTiming.rtpTimestamp - lastLoggedTiming.rtpTimestamp;
                const bool comparable = loggedFrameIndex != 0 &&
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
                lastLoggedTiming = activeTiming;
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
                        << queueAgeMs << ","
                        << std::chrono::duration<double, std::milli>(presentedAt - queuedAt).count() << ","
                        << depthSkips << ","
                        << expiredBeforeDecode << ","
                        << expiredBeforePresent << ","
                        << waitTimeouts << ","
                        << clientQueuePushFails.load(std::memory_order_relaxed) << ","
                        << decoderResets << ","
                        << activeDecodeGeneration << ","
                        << hostIntervalMs << ","
                        << arrivalIntervalMs << ","
                        << arrivalIntervalMs - hostIntervalMs << ","
                        << activeTiming.rtpTimestamp << ","
                        << activeTiming.assemblyIndex << ","
                        << firstPacketIntervalMs << ","
                        << lastPacketIntervalMs << ","
                        << Milliseconds(rtp.lastPacket - rtp.firstPacket).count() << ","
                        << rtp.maxPacketGapMs << ","
                        << rtp.reorderWaitMs << ","
                        << rtp.packetCount << ","
                        << activeTiming.nackTotal << ","
                        << activeTiming.reorderedTotal << "\n";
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
    rtc::WebSocket ws;
    auto signalingCallbacks = std::make_shared<SessionGate>();
    std::thread renderThread;
    auto stopRuntime = [&](WebRTCClient* activeClient) noexcept {
        inputHandler.SetInputCallback({});
        signalingCallbacks->Retire();
        activeClient->Shutdown();
        try {
            ws.resetCallbacks();
            ws.close();
        } catch (const std::exception& error) {
            std::cerr << "[Client ERROR] WebSocket close failed: " << error.what() << std::endl;
        }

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
            queuedAt = pkt.queuedAt;
            presentationDeadline = queuedAt + VIDEO_QUEUE_AGE_LIMIT;
            const auto dequeuedAt = std::chrono::steady_clock::now();
            if (dequeuedAt >= presentationDeadline) {
                ++expiredBeforeDecode;
                abandonedVideoGeneration.store(decoderGeneration, std::memory_order_release);
                continue;
            }
            const auto queuedDepth = videoQueue.Size();
            queueAgeMs = std::chrono::duration<double, std::milli>(dequeuedAt - queuedAt).count();

            metrics.frameSizeKb = static_cast<float>(pkt.data.size() - AV_INPUT_BUFFER_PADDING_SIZE) / 1024.0f;
            metrics.videoQueueSize = queuedDepth;
            metrics.frameIntervalMs = pkt.frameIntervalMs;
            metrics.frameJitterMs = pkt.frameJitterMs;
            metrics.bitrateMbps = pkt.networkMetrics.bitrateMbps;
            metrics.lossRatePct = pkt.networkMetrics.lossRatePct;
            metrics.lostPacketsTotal = pkt.networkMetrics.lostPacketsTotal;

            activeTiming = {pkt.queuedAt, pkt.generation, pkt.assemblyIndex,
                            static_cast<uint32_t>((pkt.captureTimestampUs * 9 + 99) / 100),
                            pkt.networkMetrics.rtp, pkt.networkMetrics.nackTotal, pkt.networkMetrics.reorderedTotal};
            decodeStartTime = std::chrono::high_resolution_clock::now();
            activeDecodeGeneration = pkt.generation;
            const auto decodeStatus = decoder.Decode(pkt.data, true);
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

    client.SetAudioCallback([&](const uint8_t* data, size_t size) {
        audioPlayer.DecodeAndPlay(data, size);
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

    ws.onOpen(SessionGate::Guard(signalingCallbacks, [&]() {
        std::cout << "[Client WS] Connected, registering as client..." << std::endl;
        if (TrySendRtc(ws, MakeSignalingRegistration("client").dump(), "Register Client") == RtcSendResult::Failed) {
            client.OnSignalingDisconnected();
        }
    }));

    ws.onMessage(SessionGate::Guard(signalingCallbacks, [&](std::variant<rtc::binary, std::string> data) {
        const auto limit = ws.maxMessageSize();
        if (const auto* message = std::get_if<std::string>(&data);
            message && !message->empty() && message->size() <= limit) {
            client.ProcessSignalingMessage(*message);
        } else if (const auto* bin = std::get_if<rtc::binary>(&data);
                   bin && !bin->empty() && bin->size() <= limit) {
            client.ProcessSignalingMessage(std::string(reinterpret_cast<const char*>(bin->data()), bin->size()));
        }
    }));
    ws.onClosed(SessionGate::Guard(signalingCallbacks, [&]() {
        client.OnSignalingDisconnected();
    }));
    ws.onError(SessionGate::Guard(signalingCallbacks, [&](const std::string&) {
        client.OnSignalingDisconnected();
    }));

    client.SetSignalingSender([&](const std::string& msg) {
        if (ws.isOpen() && TrySendRtc(ws, msg, "Send Client signaling message") == RtcSendResult::Failed) {
            client.OnSignalingDisconnected();
        }
    });

    ws.open(signalingUrl);

    bool running = true;
    SDL_Event event;

    while (running && !renderFailed.load(std::memory_order_relaxed)) {
        while (!renderFailed.load(std::memory_order_relaxed) && SDL_PollEvent(&event)) {
            if (event.type == cursorShapeEventId) {
                auto eventData = cursorShapes.Take(event.user.data1);
                if (eventData) {
                    inputHandler.UpdateCursorShape(eventData->shape, eventData->pixels.data());
                }
            } else if (event.type == cursorPositionEventId) {
                auto posData = cursorPositions.Take(event.user.data1);
                if (posData) {
                    inputHandler.UpdateCursorPosition(*posData);
                }
            } else if (event.type == SDL_QUIT) {
                running = false;
                break;
            } else if (event.type == SDL_KEYDOWN) {
                bool isCtrl = (SDL_GetModState() & KMOD_CTRL) != 0;
                bool isShift = (SDL_GetModState() & KMOD_SHIFT) != 0;

                if (isCtrl && isShift && event.key.keysym.scancode == SDL_SCANCODE_H) {
                    toggleHudRequested.store(true);
                    signalVideo();
                } else if (isCtrl && isShift && event.key.keysym.scancode == SDL_SCANCODE_L) {
                    if (!isLogging.load()) {
                        std::lock_guard<std::mutex> lock(logMutex);
                        logFile.open("perf_log.csv", std::ios::out | std::ios::trunc);
                        if (logFile.is_open()) {
                            logFile << "frame_index,fps,bitrate_mbps,frame_kb,loss_pct,lost_total,interval_ms,jitter_ms,wait_ms,decode_ms,blt_ms,present_ms,render_ms,queue_size,"
                                       "present_interval_ms,queue_age_ms,age_at_present_ms,depth_skips_total,expired_before_decode_total,"
                                       "expired_before_present_total,wait_timeouts_total,queue_rejects_total,decoder_resets_total,generation,"
                                       "host_interval_ms,arrival_interval_ms,delivery_delta_ms,rtp_timestamp,assembly_index,"
                                       "first_packet_interval_ms,last_packet_interval_ms,assembly_span_ms,max_packet_gap_ms,"
                                       "reorder_wait_ms,rtp_packet_count,nack_total,reordered_total\n";
                            loggedFrameIndex = 0;
                            isLogging.store(true);
                            std::cout << "[Client] Started CSV logging to perf_log.csv" << std::endl;
                        }
                    } else {
                        isLogging.store(false);
                        std::lock_guard<std::mutex> lock(logMutex);
                        if (logFile.is_open()) {
                            logFile.close();
                            std::cout << "[Client] Stopped CSV logging. Saved to perf_log.csv" << std::endl;
                        }
                    }
                } else {
                    inputHandler.ProcessEvent(event);
                }
            } else if (event.type == SDL_AUDIODEVICEADDED && event.adevice.iscapture == 0) {
                audioPlayer.TryOpenDevice();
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
                inputHandler.ProcessEvent(event);
            }
        }
        SDL_Delay(1);
    }

    return renderFailed.load(std::memory_order_relaxed) ? -1 : 0;
} catch (const std::exception& error) {
    std::cerr << "[Client FATAL] " << error.what() << std::endl;
    return -1;
}
