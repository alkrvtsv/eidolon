#pragma once

#include "network/hevc_recovery.h"
#include "network/stream_trace.h"
#include "protocol.h"
#include "session_execution.h"
#include "wlan_session.h"
#include <rtc/rtc.hpp>
#include <memory>
#include <functional>
#include <atomic>
#include <string>
#include <vector>
#include "network/rtp_reorder.h"
#include <mutex>
#include <utility>
#include <chrono>

class WebRTCClient {
public:
    struct RtpFrameMetrics {
        std::chrono::steady_clock::time_point firstPacket{};
        std::chrono::steady_clock::time_point lastPacket{};
        PacketTiming firstArrival{};
        double maxPacketGapMs{0};
        double reorderWaitMs{0};
        size_t packetCount{0};
    };

    struct NetworkMetrics {
        float bitrateMbps{0.0f};
        float lossRatePct{0.0f};
        uint64_t lostPacketsTotal{0};
        uint64_t nackTotal{0};
        uint64_t reorderedTotal{0};
        RtpFrameMetrics rtp{};
    };

    enum class VideoSubmission { Queued, QueueFull, Rejected };

    using VideoCallback =
        std::function<VideoSubmission(std::span<const uint8_t>, uint64_t, const NetworkMetrics&, bool)>;

    StreamTrace trace;

    WebRTCClient();
    ~WebRTCClient() noexcept;

    bool Initialize();
    void Shutdown() noexcept;

    void ProcessSignalingMessage(const std::string& msg);
    void OnSignalingDisconnected();
    void SendInputData(const uint8_t* data, size_t size);
    void SendInputHeartbeat();
    bool TakeInputReset() { return resetInput_.exchange(false, std::memory_order_relaxed); }
    void SendClientConfig(const ClientConfigMessage& config);

    void SetSignalingSender(std::function<void(const std::string&)> callback) {
        signalingSend_ = std::move(callback);
    }
    void SetVideoCallback(VideoCallback callback) {
        videoCallback_ = std::move(callback);
    }
    void SetAudioCallback(std::function<void(const uint8_t* data, size_t size)> callback) {
        audioCallback_ = std::move(callback);
    }
    void SetAudioResetCallback(std::function<void()> callback) {
        audioResetCallback_ = std::move(callback);
    }
    void SetCursorShapeCallback(std::function<void(const CursorShapeMessage&, const uint8_t*)> callback) {
        cursorShapeCallback_ = std::move(callback);
    }
    void SetCursorPositionCallback(std::function<void(const CursorPositionMessage&)> callback) {
        cursorPositionCallback_ = std::move(callback);
    }
    void SetDecoderResetCallback(std::function<void()> callback) {
        decoderResetCallback_ = std::move(callback);
    }

    bool IsConnected() const { return connected_; }

private:
    friend struct VideoRecoveryTest;
    enum class VideoInputState { Initializing, WaitingForIDR, Decoding, Stopped };
    enum class AssemblyState { Empty, Collecting, DiscardUntilMarker, RejectedTimestamp };

    struct BufferedPacket {
        std::vector<uint8_t> bytes;
        PacketTiming timing{};
        bool arrivedAhead{false};
    };

    PacketTiming previousPacket_{};
    PacketTiming::Clock::time_point previousEnd_{};
    bool havePreviousPacket_{false};

    void OnRtpPacketReceived(const uint8_t* data, size_t size, PacketTiming& timing);
    void DrainReorderBuffer(PacketTiming::Clock::time_point now);
    void ProcessOrderedPacket(const BufferedPacket& packet);
    void RejectCurrentVideoFrame();
    void ClearVideoAssembly() noexcept;
    void DispatchAssembledFrame();
    void BeginVideoRecovery(std::chrono::steady_clock::time_point now);
    void CheckAndSendFeedback(PacketTiming& timing);
    void HandleSignalingMessage(const std::string& msg);
    void ApplyClientConfig(const ClientConfigMessage& config);
    void CloseSession() noexcept;
    void RecreatePeerConnection();
    void OnSessionDeadline();
    void RecordVideoProgress(bool startsGeneration);
    void SendNack(uint16_t firstSeq, uint16_t count);

    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::Track> videoTrack_;

    std::atomic<std::shared_ptr<rtc::DataChannel>> inputMotionChannel_;
    std::atomic<std::shared_ptr<rtc::DataChannel>> inputStateChannel_;
    std::shared_ptr<rtc::DataChannel> audioChannel_;
    std::shared_ptr<rtc::DataChannel> cursorChannel_;
    std::atomic<std::shared_ptr<rtc::DataChannel>> controlChannel_;

    WlanSession wlan_{WlanSession::Role::Client};
    SessionExecutor sessionExecutor_;
    std::atomic<std::shared_ptr<SessionGate>> session_;
    std::atomic<bool> connected_{false};
    std::atomic<bool> resetInput_{false};
    bool hasRemoteDescription_{false};
    bool restartRequested_{false};
    std::string signalingSessionId_;
    std::vector<rtc::Candidate> pendingCandidates_;

    ClientConfigMessage pendingConfig_{};
    bool hasPendingConfig_{false};

    std::mutex receiveMutex_;
    RtpReorder<BufferedPacket> reorderBuffer_;
    std::vector<std::chrono::steady_clock::time_point> frameArrivals_;

    std::vector<uint8_t> assembledFrameBuffer_;
    std::vector<uint8_t> fuBuffer_;
    uint32_t currentFrameTimestamp_{0};
    std::size_t framePacketCount_{0};
    bool frameHasIdr_{false};
    AssemblyState assemblyState_{AssemblyState::Empty};
    VideoInputState videoInputState_{VideoInputState::Stopped};
    Hevc::Recovery hevcRecovery_;
    std::optional<Hevc::PictureSize> videoSize_;
    static constexpr auto IDR_MIN_INTERVAL = std::chrono::milliseconds(150);
    static constexpr auto IDR_MAX_RETRY_INTERVAL = std::chrono::milliseconds(500);
    static constexpr auto VIDEO_WATCHDOG_INTERVAL = std::chrono::milliseconds(500);

    struct IdrRequestState {
        std::chrono::steady_clock::time_point lastFrame{};
        std::chrono::steady_clock::time_point lastAttempt{};
        std::chrono::steady_clock::time_point retryAt{};
        std::chrono::milliseconds retryInterval{IDR_MIN_INTERVAL};
        bool waiting{true};
        bool urgent{true};
    };

    std::mutex idrRequestMutex_;
    IdrRequestState idrRequest_;
    std::atomic<bool> watchdogResetRequested_{false};
    NetworkMetrics networkMetrics_;

    uint32_t periodReceivedPackets_{0};
    uint32_t periodLostPackets_{0};
    std::chrono::steady_clock::time_point lastFeedbackTime_;

    size_t periodByteCount_{0};
    std::function<void(const std::string&)> signalingSend_;
    VideoCallback videoCallback_;
    std::function<void(const uint8_t* data, size_t size)> audioCallback_;
    std::function<void()> audioResetCallback_;
    std::function<void(const CursorShapeMessage&, const uint8_t*)> cursorShapeCallback_;
    std::function<void(const CursorPositionMessage&)> cursorPositionCallback_;
    std::function<void()> decoderResetCallback_;
};
