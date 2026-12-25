#pragma once

#include "protocol.h"
#include "session_execution.h"
#include "wlan_session.h"
#include <rtc/rtc.hpp>
#include <memory>
#include <functional>
#include <atomic>
#include <vector>
#include <string>
#include <utility>
#include <chrono>
#include <deque>
#include <mutex>

class WebRTCStreamer {
public:
    WebRTCStreamer();
    ~WebRTCStreamer() noexcept;

    bool Initialize();
    void Shutdown() noexcept;

    void ProcessSignalingMessage(const std::string& msg);
    void OnSignalingDisconnected();
    
    struct FeedbackSample {
        uint32_t count{};
        float lossPct{};
    };
    FeedbackSample LatestFeedback() const { return feedback_.load(std::memory_order_relaxed); }

    struct VideoSubmission {
        bool submitted{false};
        bool recoveryPoint{false};
        uint32_t rtpTimestamp{0};
        size_t packetCount{0};
        uint16_t firstSequence{};
        std::chrono::steady_clock::time_point firstSend{};
    };

    VideoSubmission SendVideoFrame(const uint8_t* data, size_t size, uint64_t captureTimestampUs);
    void SendAudioFrame(const uint8_t* data, size_t size);
    void SendCursorShape(const CursorShapeMessage& shape, const uint8_t* data);
    void SendCursorPosition(const CursorPositionMessage& pos);

    void SetSignalingSender(std::function<void(const std::string&)> callback) {
        signalingSend_ = std::move(callback);
    }
    void SetInputCallback(std::function<void(const uint8_t* data, size_t size)> callback) {
        inputCallback_ = std::move(callback);
    }
    void SetInputResetCallback(std::function<void()> callback) {
        inputResetCallback_ = std::move(callback);
    }
    void SetControlCallback(std::function<void(ControlCommandType)> callback) {
        controlCallback_ = std::move(callback);
    }
    void SetClientConfigCallback(std::function<void(const ClientConfigMessage&)> callback) {
        clientConfigCallback_ = std::move(callback);
    }
    void SetBitrateChangeCallback(std::function<void(uint32_t)> callback) {
        bitrateChangeCallback_ = std::move(callback);
    }

    bool IsPeerConnected() const { return peerConnected_; }

private:
    void CreatePeerConnection(const std::string& sessionId);
    void CloseSession() noexcept;
    void SetPeerConnected(bool connected);
    void HandleSignalingMessage(const std::string& msg);
    void SetupDataChannels(const std::shared_ptr<SessionGate>& session);
    void HandleInputMessage(InputProtocol::Stream stream, std::span<const uint8_t> bytes);
    void HandleControlMessage(std::span<const uint8_t> bytes);
    bool SendRtpPacket(const uint8_t* payload, size_t payloadSize, bool marker, uint32_t rtpTimestamp, VideoSubmission& submission);
    void OnNetworkFeedback(const NetworkFeedbackMessage& fb);
    void RetransmitPackets(const NackMessage& nack);

    struct StoredRtpPacket {
        uint16_t seq{0};
        std::vector<uint8_t> data;
    };
    std::deque<StoredRtpPacket> retransmitBuffer_;
    std::mutex retransmitMutex_;
    static constexpr size_t kMaxRetransmitBufferSize = 1024;

    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::Track> videoTrack_;
    
    std::shared_ptr<rtc::DataChannel> inputMotionChannel_;
    std::shared_ptr<rtc::DataChannel> inputStateChannel_;
    std::shared_ptr<rtc::DataChannel> audioChannel_;
    std::shared_ptr<rtc::DataChannel> cursorChannel_;
    std::shared_ptr<rtc::DataChannel> controlChannel_;

    WlanSession wlan_{WlanSession::Role::Host};
    SessionExecutor sessionExecutor_;
    std::atomic<std::shared_ptr<SessionGate>> session_;
    std::vector<uint8_t> rtpPacketBuffer_;
    std::atomic<bool> peerConnected_{false};
    std::mutex inputMutex_;
    bool inputStateClosed_{false};
    std::optional<uint32_t> lastAbsoluteInputSequence_;
    bool hasRemoteDescription_{false};
    bool signalingClosed_{false};
    std::string signalingSessionId_;
    std::vector<rtc::Candidate> pendingCandidates_;

    uint16_t rtpSequenceNumber_{0};
    uint32_t rtpSsrc_{0x12345678};

    std::atomic<FeedbackSample> feedback_{};
    uint32_t currentBitrateBps_{20'000'000};
    uint32_t maxBitrateBps_{35'000'000};
    static constexpr uint32_t kMinBitrateBps = 8'000'000;
    std::chrono::steady_clock::time_point lastBitrateIncreaseTime_;

    std::function<void(const std::string&)> signalingSend_;
    std::function<void(const uint8_t* data, size_t size)> inputCallback_;
    std::function<void()> inputResetCallback_;
    std::function<void(ControlCommandType)> controlCallback_;
    std::function<void(const ClientConfigMessage&)> clientConfigCallback_;
    std::function<void(uint32_t)> bitrateChangeCallback_;
};
