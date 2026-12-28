#include "protocol.h"
#include "mmcss.h"
#include "spsc_queue.h"
#include "capture/dxgi_capturer.h"
#include "capture/desktop_frame.h"
#include "capture/frame_pacer.h"
#include "color_converter/d3d11_video_processor.h"
#include "encoder/nvenc_encoder.h"
#include "audio/wasapi_opus_capturer.h"
#include "input/windows_input_injector.h"
#include "signaling_client.h"
#include "network/webrtc_streamer.h"
#include <rtc/rtc.hpp>
#include <iostream>
#include <fstream>
#include <system_error>
#include <iomanip>
#include <thread>
#include <atomic>
#include <chrono>
#include <windows.h>
#include <mmsystem.h>
#include "performance_log.h"
#include "connection_log.h"
#include "wlan_trace.h"
#include <string_view>

#pragma comment(lib, "winmm.lib")

namespace {

using VideoClock = std::chrono::steady_clock;
using VideoMilliseconds = std::chrono::duration<double, std::milli>;

struct HostFrameSample {
    VideoClock::time_point capturedAt{};
    VideoClock::time_point sentAt{};
    NVENCEncoder::FrameTimings timings{};
    WebRTCStreamer::VideoSubmission submission{};
    double convertMs{0};
    double sendMs{0};
    uint32_t targetBps{};
    uint32_t configuredBps{};
    uint32_t targetFps{};
    const char* fpsSwitch{};
    double fpsSwitchMs{};
    uint64_t audioEncoded{};
    WebRTCStreamer::FeedbackSample feedback{};
    size_t frameBytes{0};
    bool idr{false};
    bool repeat{false};
    uint64_t droppedSamples{0};
};

constexpr size_t HOST_SAMPLE_CAPACITY = 1024;
using HostSampleQueue = SPSCQueue<HostFrameSample, HOST_SAMPLE_CAPACITY>;

void WriteHostSamples(std::stop_token stop, HostSampleQueue& queue, bool freshLog) noexcept {
    try {
        constexpr std::streamoff MAX_LOG_BYTES = 64 * 1024 * 1024;
        std::ofstream file;
        file.exceptions(std::ios::badbit | std::ios::failbit);
        WlanTrace wlanTrace;
        const auto origin = VideoClock::now();
        if (freshLog) {
            const auto path = OpenPerformanceLog(file, "host_perf_log");
            if (path.empty()) {
                std::cerr << "[Host] Cannot create new CSV log\n";
                return;
            }
            wlanTrace.Start(path, origin);
            std::cout << "[Host] Recording " << path << '\n';
        } else {
            file.open("host_perf_log.csv", std::ios::app | std::ios::ate);
        }
        if (file.tellp() == std::streampos(0)) {
            file << "rtp_timestamp,capture_interval_ms,convert_ms,gpu_wait_ms,encode_picture_ms,lock_bitstream_ms,"
                    "frame_bytes,rtp_packets,send_ms,send_interval_ms,idr,repeat_frame,log_drops_total";
            if (freshLog) file << ",first_send_seq,first_send_interval_ms,packet_send_span_ms,"
                                  "target_bps,nvenc_bps,feedback_total,feedback_loss_pct,audio_encoded_total,first_send_us,"
                                  "target_fps,fps_switch,fps_switch_ms";
            file << '\n';
        }
        file << std::fixed << std::setprecision(4);
        VideoClock::time_point lastCapture{};
        VideoClock::time_point lastSend{}, lastFirstSend{};
        bool havePrevious = false;
        for (;;) {
            if (file.tellp() >= std::streampos(MAX_LOG_BYTES)) {
                std::cerr << "[Host] CSV reached the size limit, logging stopped. Use --record for a new file next launch.\n";
                return;
            }
            const bool stopping = stop.stop_requested();
            HostFrameSample sample;
            size_t count = 0;
            while (count < HOST_SAMPLE_CAPACITY && queue.Pop(sample)) {
                const double captureInterval = havePrevious ?
                    VideoMilliseconds(sample.capturedAt - lastCapture).count() : 0.0;
                const double sendInterval = havePrevious ?
                    VideoMilliseconds(sample.sentAt - lastSend).count() : 0.0;
                file << sample.submission.rtpTimestamp << ',' << captureInterval << ',' << sample.convertMs << ','
                     << sample.timings.gpuWaitMs << ',' << sample.timings.encodePictureMs << ','
                     << sample.timings.lockBitstreamMs << ',' << sample.frameBytes << ','
                     << sample.submission.packetCount << ',' << sample.sendMs << ',' << sendInterval << ','
                     << sample.idr << ',' << sample.repeat << ',' << sample.droppedSamples;
                if (freshLog) {
                    const auto first = sample.submission.firstSend;
                    file << ',' << sample.submission.firstSequence << ','
                         << (havePrevious ? VideoMilliseconds(first - lastFirstSend).count() : 0.0) << ','
                         << VideoMilliseconds(sample.sentAt - first).count() << ','
                         << sample.targetBps << ',' << sample.configuredBps << ',' << sample.feedback.count << ',' << sample.feedback.lossPct
                         << ',' << sample.audioEncoded << ','
                         << std::chrono::duration_cast<std::chrono::microseconds>(first - origin).count()
                         << ',' << sample.targetFps << ',';
                    if (sample.fpsSwitch) file << sample.fpsSwitch << ',' << sample.fpsSwitchMs;
                    else file << ',';
                    lastFirstSend = first;
                }
                file << '\n';
                lastCapture = sample.capturedAt;
                lastSend = sample.sentAt;
                havePrevious = true;
                ++count;
            }
            file.flush();
            if (stopping) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        file.close();
    } catch (const std::exception& error) {
        std::cerr << "[Host] CSV logging stopped: " << error.what() << '\n';
    }
}

void ConfigureEncoderRates(EncoderConfig& config, VideoRates rates) {
    config.frameRateNum = rates.fps;
    config.frameRateDen = 1;
    config.bitRate = rates.bitrateBps;
    config.maxBitRate = static_cast<uint32_t>(rates.bitrateBps * 1.25);
    config.vbvBufferSize = static_cast<uint32_t>(rates.bitrateBps / rates.fps * 1.5);
}

std::atomic<bool> stopRequested{false};

BOOL WINAPI HandleConsoleControl(DWORD controlType) {
    if (controlType != CTRL_C_EVENT) {
        return FALSE;
    }
    stopRequested.store(true, std::memory_order_relaxed);
    return TRUE;
}

class HostRuntime {
public:
    HostRuntime() : consoleHandlerRegistered_(SetConsoleCtrlHandler(HandleConsoleControl, TRUE) != FALSE),
                    previousExecutionState_(SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED)),
                    timerPeriodActive_(timeBeginPeriod(1) == TIMERR_NOERROR) {}

    ~HostRuntime() {
        if (timerPeriodActive_) {
            timeEndPeriod(1);
        }
        if (previousExecutionState_) {
            SetThreadExecutionState(previousExecutionState_);
        }
        if (consoleHandlerRegistered_) {
            SetConsoleCtrlHandler(HandleConsoleControl, FALSE);
        }
    }

    HostRuntime(const HostRuntime&) = delete;
    HostRuntime& operator=(const HostRuntime&) = delete;

    bool HasConsoleHandler() const noexcept { return consoleHandlerRegistered_; }

private:
    bool consoleHandlerRegistered_;
    EXECUTION_STATE previousExecutionState_;
    bool timerPeriodActive_;
};

}

int main(int argc, char* argv[]) {
    try {
        const bool freshLog = argc > 1 && std::string_view(argv[1]) == "--record";
        if (freshLog && !ConnectionLog::Start()) std::cerr << "[Host] Cannot open connection log\n";
        ConnectionLog::Event("host_start");
        rtc::InitLogger(rtc::LogLevel::Warning);

        HostRuntime runtime;
        if (!runtime.HasConsoleHandler()) {
            std::cerr << "[Host WARNING] Console stop handler registration failed" << std::endl;
        }

        MMCSSScopedTask mmcss(L"Games");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

        std::cout << "[Host] Initializing DXGI Capturer..." << std::endl;
        DXGICapturer capturer;
        if (const HRESULT status = capturer.Initialize(); FAILED(status)) {
            ConnectionLog::Event("capture_failed", status);
            std::cerr << "[Host ERROR] DXGI capture initialization failed: " << status << '\n';
            return -1;
        }
        std::cout << "[Host] Capturer OK: " << capturer.GetWidth() << "x" << capturer.GetHeight() << std::endl;

        D3D11VideoProcessorConverter converter;
        if (!converter.Initialize(capturer.GetDevice(), capturer.GetContext(), capturer.GetWidth(), capturer.GetHeight())) {
            ConnectionLog::Event("converter_failed");
            std::cerr << "[Host ERROR] Converter failed!" << std::endl;
            return -1;
        }

        std::atomic<VideoRates> desiredVideoRates{VideoRates{}};

        EncoderConfig encConfig;
        encConfig.width = capturer.GetWidth();
        encConfig.height = capturer.GetHeight();
        ConfigureEncoderRates(encConfig, desiredVideoRates.load(std::memory_order_relaxed));

        NVENCEncoder encoder(stopRequested);
        if (!encoder.Initialize(capturer.GetDevice(), encConfig)) {
            ConnectionLog::Event("nvenc_failed");
            std::cerr << "[Host ERROR] NVENC Init failed!" << std::endl;
            return -1;
        }

        WindowsInputInjector inputInjector;
        if (!inputInjector.Initialize()) {
            std::cerr << "[Host WARNING] WindowsInputInjector failed to initialize" << std::endl;
        }

        std::atomic<uint64_t> audioEncoded{0};
        WasapiOpusCapturer audioCapturer;
        if (!audioCapturer.Initialize()) {
            std::cerr << "[Host WARNING] Audio codecs failed to initialize, audio disabled" << std::endl;
        }

        WebRTCStreamer streamer;
        if (!streamer.Initialize()) {
            ConnectionLog::Event("webrtc_init_failed");
            std::cerr << "[Host ERROR] WebRTC Init failed!" << std::endl;
            return -1;
        }

        SignalingClient signaling("ws://127.0.0.1:8080", "host");
        signaling.SetOnMessageCallback([&](const std::string& msg) {
            streamer.ProcessSignalingMessage(msg);
        });
        signaling.SetOnDisconnectCallback([&] { streamer.OnSignalingDisconnected(); });

        streamer.SetSignalingSender([&](const std::string& msg) {
            signaling.SendText(msg);
        });

        bool forceIDR = true;
        std::atomic<bool> idrRequested{false};
        bool resendCursorForIdr = false;
        auto nextIdrAttempt = std::chrono::steady_clock::time_point{};
        constexpr auto IDR_ATTEMPT_INTERVAL = std::chrono::milliseconds(200);

        streamer.SetControlCallback([&](ControlCommandType cmd) {
            if (cmd == ControlCommandType::RequestIDR) {
                idrRequested.store(true, std::memory_order_relaxed);
            }
        });

        streamer.SetVideoRatesCallback([&](VideoRates rates) {
            desiredVideoRates.store(rates, std::memory_order_relaxed);
        });

        streamer.SetInputCallback([&](const uint8_t* data, size_t size) {
            if (size == 0) return;
            const std::span bytes(data, size);
            switch (static_cast<MessageType>(bytes.front())) {
            case MessageType::InputMouseAbsolute:
                if (const auto msg = ReadProtocolMessage<MouseAbsoluteMessage>(bytes)) {
                    inputInjector.InjectMouseAbsolute(msg->x, msg->y);
                }
                break;
            case MessageType::InputMouseRelative:
                if (const auto msg = ReadProtocolMessage<MouseRelativeMessage>(bytes)) {
                    inputInjector.InjectMouseRelative(msg->deltaX, msg->deltaY);
                }
                break;
            case MessageType::InputMouseButton:
                if (const auto msg = ReadProtocolMessage<MouseButtonMessage>(bytes);
                    msg && msg->button >= 1 && msg->button <= 5 && msg->pressed <= 1) {
                    inputInjector.InjectMouseButton(msg->button, msg->pressed != 0);
                }
                break;
            case MessageType::InputMouseWheel:
                if (const auto msg = ReadProtocolMessage<MouseWheelMessage>(bytes)) {
                    inputInjector.InjectMouseWheel(msg->deltaX, msg->deltaY);
                }
                break;
            case MessageType::InputKeyboard:
                if (const auto msg = ReadProtocolMessage<KeyboardMessage>(bytes);
                    msg && msg->vkCode >= 1 && msg->vkCode <= 254 && msg->pressed <= 1) {
                    inputInjector.InjectKeyboard(msg->vkCode, msg->pressed != 0);
                }
                break;
            default:
                break;
            }
        });
        streamer.SetInputResetCallback([&]() noexcept {
            inputInjector.ReleaseAll();
        });

        std::atomic<uint64_t> sentFrames{0};
        std::atomic<uint64_t> currentCaptureTimestampUs{0};
        std::atomic<uint64_t> capturedFramesCount{0};
        std::atomic<uint64_t> lastSendTimestampMs{0};
        std::atomic<uint64_t> sendFailsCount{0};
        bool recoveryFrameSubmitted = false;
        HostSampleQueue samples;
        HostFrameSample sample;
        uint64_t droppedSamples = 0;
        std::atomic<bool> logging{true};
        std::jthread sampleWriter;
        try {
            sampleWriter = std::jthread([&](std::stop_token stop) {
                WriteHostSamples(stop, samples, freshLog);
                logging.store(false, std::memory_order_relaxed);
            });
        } catch (const std::system_error& error) {
            logging.store(false, std::memory_order_relaxed);
            std::cerr << "[Host] Cannot start CSV logging: " << error.what() << '\n';
        }

        encoder.SetEncodedFrameCallback([&](const uint8_t* data, size_t size) {
            if (!streamer.IsPeerConnected()) {
                forceIDR = true;
                return;
            }
            const auto captureUs = currentCaptureTimestampUs.load(std::memory_order_relaxed);
            const auto sendStart = VideoClock::now();
            const auto sent = streamer.SendVideoFrame(data, size, captureUs);
            sample.sentAt = VideoClock::now();
            sample.sendMs = VideoMilliseconds(sample.sentAt - sendStart).count();
            sample.submission = sent;
            sample.frameBytes = size;
            if (!sent.submitted) {
                sendFailsCount.fetch_add(1, std::memory_order_relaxed);
                forceIDR = true;
                return;
            }
            recoveryFrameSubmitted = sent.recoveryPoint;
            sentFrames.fetch_add(1, std::memory_order_relaxed);
            const auto nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
            lastSendTimestampMs.store(nowMs, std::memory_order_relaxed);
        });

        auto encodeVideoFrame = [&](VideoClock::time_point now, bool repeatFrame, double convertMs) {
            const auto timestampUs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                now.time_since_epoch()).count());
            currentCaptureTimestampUs.store(timestampUs, std::memory_order_relaxed);
            recoveryFrameSubmitted = false;
            sample.submission = {};
            const bool requestIdr = forceIDR && now >= nextIdrAttempt && streamer.IsPeerConnected();
            if (requestIdr) {
                nextIdrAttempt = now + IDR_ATTEMPT_INTERVAL;
                if (resendCursorForIdr) {
                    capturer.ResendCursorState();
                    resendCursorForIdr = false;
                }
            }
            const auto result = repeatFrame ? encoder.EncodeLastValidSlot(requestIdr) : encoder.EncodeCurrentSlot(requestIdr);
            if (result.status == EncodeStatus::FrameReady && sample.submission.submitted &&
                logging.load(std::memory_order_relaxed)) {
                sample.targetBps = encConfig.bitRate;
                sample.configuredBps = encoder.ConfiguredBitrate();
                sample.targetFps = encConfig.frameRateNum;
                sample.feedback = streamer.LatestFeedback();
                sample.audioEncoded = audioEncoded.load(std::memory_order_relaxed);
                sample.capturedAt = now;
                sample.timings = encoder.GetFrameTimings();
                sample.convertMs = convertMs;
                sample.idr = result.isIdr;
                sample.repeat = repeatFrame;
                sample.droppedSamples = droppedSamples;
                if (!samples.Push(sample)) ++droppedSamples;
                else sample.fpsSwitch = nullptr;
            }
            if (result.status == EncodeStatus::Fatal) {
                std::cerr << "[Host ERROR] NVENC session failed while encoding video\n";
                return result.status;
            }
            if (result.status == EncodeStatus::Stopped) {
                return result.status;
            }
            if (result.status == EncodeStatus::Retry) {
                forceIDR = true;
            } else if (result.isIdr && recoveryFrameSubmitted) {
                forceIDR = false;
            }
            return result.status;
        };

        auto restartVideoPipeline = [&] {
            if (!encoder.Initialize(capturer.GetDevice(), encConfig)) {
                std::cerr << "[Host ERROR] NVENC reinitialization failed\n";
                return false;
            }
            if (!converter.Initialize(capturer.GetDevice(), capturer.GetContext(), capturer.GetWidth(), capturer.GetHeight())) {
                std::cerr << "[Host ERROR] Converter reinitialization failed\n";
                return false;
            }
            forceIDR = true;
            nextIdrAttempt = {};
            return true;
        };

        using Frame = DesktopFrame<ComPtr<ID3D11Texture2D>>;
        Frame desktop;
        FramePacer pacer;
        auto recoverDesktop = [&] {
            desktop = {};
            pacer = {};
            std::cout << "[Host WARNING] Reinitializing desktop capture\n";
            HRESULT lastFailure = S_OK;
            while (!stopRequested.load(std::memory_order_relaxed)) {
                const HRESULT status = capturer.Initialize();
                if (SUCCEEDED(status)) {
                    if (stopRequested.load(std::memory_order_relaxed)) return false;
                    encConfig.width = capturer.GetWidth();
                    encConfig.height = capturer.GetHeight();
                    ConfigureEncoderRates(encConfig, desiredVideoRates.load(std::memory_order_relaxed));
                    if (!restartVideoPipeline()) return false;
                    sample.fpsSwitch = nullptr;
                    std::cout << "[Host] Desktop restored: " << encConfig.width << "x" << encConfig.height << '\n';
                    return true;
                }
                if (status != lastFailure) {
                    std::cerr << "[Host DXGI] Capture reinitialization failed: " << status << '\n';
                    lastFailure = status;
                }
                if (status != DXGI_ERROR_ACCESS_LOST && status != DXGI_ERROR_SESSION_DISCONNECTED &&
                    status != DXGI_ERROR_UNSUPPORTED && status != DXGI_ERROR_NOT_FOUND && status != E_ACCESSDENIED) {
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            return false;
        };

        audioCapturer.SetEncodedAudioCallback([&](const uint8_t* data, size_t size) {
            audioEncoded.fetch_add(1, std::memory_order_relaxed);
            streamer.SendAudioFrame(data, size);
        });

        capturer.SetCursorShapeCallback([&](const CursorShapeMessage& shape, const uint8_t* data) {
            streamer.SendCursorShape(shape, data);
        });

        capturer.SetCursorPositionCallback([&](const CursorPositionMessage& pos) {
            streamer.SendCursorPosition(pos);
        });

        bool hasInitialFrame = false;
        std::cout << "[Host] Waiting for initial desktop frame..." << std::endl;
        while (!hasInitialFrame && !stopRequested.load(std::memory_order_relaxed)) {
            ComPtr<ID3D11Texture2D> capturedTexture;
            CaptureStatus status = capturer.AcquireFrame(capturedTexture.GetAddressOf(), 50);
            if (status == CaptureStatus::Success) {
                ID3D11Texture2D* nextSlotTex = encoder.GetNextInputTexture();
                const bool converted = nextSlotTex && converter.ConvertTo(capturedTexture.Get(), nextSlotTex);
                capturedTexture.Reset();
                status = capturer.ReleaseFrame();
                if (status == CaptureStatus::Success) {
                    if (!converted) {
                        std::cerr << "[Host ERROR] First desktop frame conversion failed\n";
                        return -1;
                    }
                    const auto result = encoder.EncodeCurrentSlot(true);
                    if (result.status == EncodeStatus::Stopped) return 0;
                    if (result.status == EncodeStatus::Fatal) {
                        std::cerr << "[Host ERROR] NVENC failed while encoding the first frame\n";
                        return -1;
                    }
                    hasInitialFrame = result.status == EncodeStatus::FrameReady;
                    if (hasInitialFrame) {
                        desktop.Update(nextSlotTex, 0.0);
                        desktop.Encoded();
                    }
                    continue;
                }
            }
            if (status == CaptureStatus::AccessLost && !recoverDesktop()) {
                return stopRequested.load(std::memory_order_relaxed) ? 0 : -1;
            }
            if (status == CaptureStatus::Error) return -1;
            if (status == CaptureStatus::Timeout) {
                inputInjector.InjectMouseRelative(0, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        if (stopRequested.load(std::memory_order_relaxed)) {
            return 0;
        }
        std::cout << "[Host] Initial desktop frame captured OK!" << std::endl;

        auto stopNetwork = [&](WebRTCStreamer* activeStreamer) noexcept {
            signaling.Disconnect();
            activeStreamer->Shutdown();
            audioCapturer.Stop();
        };
        const std::unique_ptr<WebRTCStreamer, decltype(stopNetwork)> networkScope(&streamer, stopNetwork);
        ConnectionLog::Event("host_ready");
        signaling.Connect();
        if (!audioCapturer.Start()) {
            std::cerr << "[Host WARNING] Audio capture did not start\n";
        }
        std::cout << "[Host] IDR-only video pipeline ready and running..." << std::endl;

        auto lastEncodeTime = std::chrono::steady_clock::now();
        auto lastAnomalyReportTime = std::chrono::steady_clock::now();

        while (!stopRequested.load(std::memory_order_relaxed)) {
            if (streamer.IsPeerConnected()) {
                auto currentMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                uint64_t lastMs = lastSendTimestampMs.load(std::memory_order_relaxed);
                if (lastMs > 0 && currentMs > lastMs) {
                    uint64_t stallDurationMs = currentMs - lastMs;
                    if (stallDurationMs >= 500) {
                        auto nowReport = std::chrono::steady_clock::now();
                        if (std::chrono::duration_cast<std::chrono::milliseconds>(nowReport - lastAnomalyReportTime).count() >= 1000) {
                            std::cerr << "[Host ANOMALY] Video stream stalled for " << stallDurationMs
                                    << " ms | Captured: " << capturedFramesCount.load(std::memory_order_relaxed)
                                    << " | Submitted: " << sentFrames.load(std::memory_order_relaxed)
                                    << " | SendFails: " << sendFailsCount.load(std::memory_order_relaxed) << std::endl;
                            lastAnomalyReportTime = nowReport;
                        }
                    }
                }
            }
            
            const auto rates = desiredVideoRates.load(std::memory_order_relaxed);
            if (rates.fps != encConfig.frameRateNum) {
                const auto started = VideoClock::now();
                const auto previousFps = encConfig.frameRateNum;
                ConfigureEncoderRates(encConfig, rates);
                pacer = {};
                const bool live = encoder.TryReconfigureRates(encConfig);
                if (live) {
                    // The pending surface and last encoded slot are still valid.
                    forceIDR = true;
                    nextIdrAttempt = {};
                } else {
                    if (!restartVideoPipeline()) return -1;
                    desktop.RestoreAfterRestart(encoder.GetNextInputTexture(),
                        [&](const auto& dst, const auto& src) {
                            capturer.GetContext()->CopyResource(dst.Get(), src.Get());
                        });
                }
                const auto elapsedMs = VideoMilliseconds(VideoClock::now() - started).count();
                sample.fpsSwitch = live ? "live" : "restart";
                sample.fpsSwitchMs = elapsedMs;
                std::cout << "[Host] FPS " << previousFps << " -> " << rates.fps
                          << " mode=" << sample.fpsSwitch
                          << " switch_ms=" << elapsedMs << " target_bps=" << rates.bitrateBps << '\n';
            } else if (rates.bitrateBps != encConfig.bitRate) {
                ConfigureEncoderRates(encConfig, rates);
                encoder.SetBitrate(rates.bitrateBps);
            }

            if (idrRequested.exchange(false, std::memory_order_relaxed)) {
                forceIDR = true;
                resendCursorForIdr = true;
            }

            ComPtr<ID3D11Texture2D> capturedTexture;
            CaptureStatus status = capturer.AcquireFrame(capturedTexture.GetAddressOf(),
                                                         static_cast<uint32_t>(FramePacer::CaptureTimeout.count()));

            auto now = std::chrono::steady_clock::now();

            if (status == CaptureStatus::Success) {
                capturedFramesCount.fetch_add(1, std::memory_order_relaxed);
                // A later capture overwrites the same unsubmitted slot. Never hold
                // a DXGI duplication frame while waiting for the encoder deadline.
                auto* target = encoder.GetNextInputTexture();
                const auto convertStart = VideoClock::now();
                const bool converted = target && converter.ConvertTo(capturedTexture.Get(), target);
                const double convertMs = VideoMilliseconds(VideoClock::now() - convertStart).count();
                capturedTexture.Reset();
                status = capturer.ReleaseFrame();
                if (status == CaptureStatus::Success) {
                    if (!converted) {
                        std::cerr << "[Host ERROR] Desktop frame conversion failed\n";
                        return -1;
                    }
                    desktop.Update(target, convertMs);
                }
            }
            if (status == CaptureStatus::AccessLost) {
                if (!recoverDesktop()) return stopRequested.load(std::memory_order_relaxed) ? 0 : -1;
                continue;
            }
            if (status == CaptureStatus::Error) return -1;

            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - lastEncodeTime);
            const bool idrDue = forceIDR && now >= nextIdrAttempt && streamer.IsPeerConnected();
            const auto action = desktop.Select(elapsed, pacer.Interval(encConfig.frameRateNum), idrDue);
            if (action == Frame::Action::Wait) continue;
            const auto result = encodeVideoFrame(now, action == Frame::Action::Repeat, desktop.ConversionMs());
            if (result == EncodeStatus::Stopped) return 0;
            if (result == EncodeStatus::Fatal) return -1;
            if (result == EncodeStatus::FrameReady) desktop.Encoded();
            if (result == EncodeStatus::FrameReady && action == Frame::Action::Encode && !idrDue) {
                pacer.OnEncoded(encConfig.frameRateNum, elapsed);
            } else {
                pacer = {};
            }
            lastEncodeTime = now;
        }

    } catch (const std::exception& e) {
        ConnectionLog::Event("host_fatal");
        std::cerr << "[Host FATAL] Exception: " << e.what() << std::endl;
        return -1;
    } catch (...) {
        std::cerr << "[Host FATAL] Unknown unhandled exception caught!" << std::endl;
        return -1;
    }

    return 0;
}
