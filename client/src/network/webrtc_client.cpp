#include "network/webrtc_client.h"
#include "rtc_send.h"
#include "signaling_message.h"
#include <algorithm>
#include <iostream>

WebRTCClient::WebRTCClient() {
    frameArrivals_.reserve(ProtocolLimits::RTP_SEQUENCE_WINDOW);
    lastFeedbackTime_ = std::chrono::steady_clock::now();
}

WebRTCClient::~WebRTCClient() noexcept {
    Shutdown();
}

bool WebRTCClient::Initialize() {
    Shutdown();
    signalingClosed_ = false;
    sessionExecutor_.Start([this] { CloseSession(); }, [this] { OnIdrDeadline(); });
    return true;
}

void WebRTCClient::RecreatePeerConnection() {
    rtc::Configuration config;
    config.enableIceTcp = false;

    pc_ = std::make_shared<rtc::PeerConnection>(config);
    auto session = std::make_shared<SessionGate>();
    videoInputState_ = VideoInputState::Initializing;
    session_.store(session);
    sessionExecutor_.ScheduleEarlier(std::chrono::steady_clock::now());

    pc_->onLocalDescription(sessionExecutor_.Bind(session, [this](rtc::Description desc) {
        std::cout << "[WebRTC Client] Local Description (" << desc.typeString() << ") -> Signaling" << std::endl;
        if (signalingSend_) {
            auto msg = MakeSessionMessage(desc.typeString(), signalingSessionId_);
            msg["sdp"] = std::string(desc);
            signalingSend_(msg.dump());
        }
    }));

    pc_->onLocalCandidate(sessionExecutor_.Bind(session, [this](rtc::Candidate cand) {
        if (signalingSend_) {
            auto msg = MakeSessionMessage("ice_candidate", signalingSessionId_);
            msg["candidate"] = cand.candidate();
            msg["sdpMid"] = cand.mid();
            signalingSend_(msg.dump());
        }
    }));

    const auto weakSession = std::weak_ptr(session);
    pc_->onTrack(sessionExecutor_.Bind(session, [this, weakSession](std::shared_ptr<rtc::Track> track) {
        if (videoTrack_) return;
        std::cout << "[WebRTC Client] Inbound Track: " << track->description().type() << std::endl;
        videoTrack_ = std::move(track);
        BeginVideoRecovery(std::chrono::steady_clock::now());
        videoTrack_->onMessage(SessionGate::Guard(weakSession.lock(), [this](std::variant<rtc::binary, std::string> data) {
            if (std::holds_alternative<rtc::binary>(data)) {
                const auto& bin = std::get<rtc::binary>(data);
                OnRtpPacketReceived(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());
            }
        }));
    }));

    pc_->onDataChannel(sessionExecutor_.Bind(session, [this, weakSession](std::shared_ptr<rtc::DataChannel> dc) {
        const auto session = weakSession.lock();
        std::string label = dc->label();
        std::cout << "[WebRTC Client] Inbound DataChannel: " << label << std::endl;

        if (label == InputProtocol::MOTION_CHANNEL && !inputMotionChannel_.load()) {
            inputMotionChannel_.store(dc);
        } else if (label == InputProtocol::STATE_CHANNEL && !inputStateChannel_.load()) {
            inputStateChannel_.store(dc);
        } else if (label == "audio" && !audioChannel_) {
            audioChannel_ = dc;
            audioChannel_->onMessage(SessionGate::Guard(session, [this](std::variant<rtc::binary, std::string> data) {
                if (std::holds_alternative<rtc::binary>(data) && audioCallback_) {
                    const auto& bin = std::get<rtc::binary>(data);
                    if (!bin.empty() && bin.size() <= ProtocolLimits::OPUS_PACKET_BYTES) {
                        audioCallback_(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());
                    }
                }
            }));
        } else if (label == "cursor" && !cursorChannel_) {
            cursorChannel_ = dc;
            cursorChannel_->onMessage(SessionGate::Guard(session, [this](std::variant<rtc::binary, std::string> data) {
                const auto* bin = std::get_if<rtc::binary>(&data);
                if (!bin || bin->empty()) return;

                const std::span bytes(reinterpret_cast<const uint8_t*>(bin->data()), bin->size());
                if (bytes.front() == static_cast<uint8_t>(MessageType::CursorPosition)) {
                    if (const auto pos = ReadProtocolMessage<CursorPositionMessage>(bytes);
                        pos && pos->visible <= 1 && cursorPositionCallback_) {
                        cursorPositionCallback_(*pos);
                    }
                } else if (cursorShapeCallback_ && bytes.size() >= PROTOCOL_MESSAGE_SIZE<CursorShapeMessage>) {
                    constexpr auto HEADER_SIZE = PROTOCOL_MESSAGE_SIZE<CursorShapeMessage>;
                    const auto shape = ReadProtocolMessage<CursorShapeMessage>(bytes.first(HEADER_SIZE));
                    const auto pixels = bytes.subspan(HEADER_SIZE);
                    if (shape && IsValidCursorShape(*shape, pixels.size())) {
                        cursorShapeCallback_(*shape, pixels.data());
                    }
                }
            }));
        } else if (label == "control" && !controlChannel_.load()) {
            controlChannel_.store(dc);
            dc->onOpen(sessionExecutor_.Bind(session, [this]() {
                if (hasPendingConfig_) {
                    ApplyClientConfig(pendingConfig_);
                }
                sessionExecutor_.ScheduleEarlier(std::chrono::steady_clock::now());
            }));
        }
    }));

    pc_->onStateChange(sessionExecutor_.Bind(session, [this](rtc::PeerConnection::State state) {
        std::cout << "[WebRTC Client] State: " << state << std::endl;
        connected_ = (state == rtc::PeerConnection::State::Connected);
        if (connected_) wlan_.Start(*pc_);
        else wlan_.Stop();

        if (connected_) {
            restartRequested_ = false;
            if (hasPendingConfig_) {
                ApplyClientConfig(pendingConfig_);
            }
            sessionExecutor_.ScheduleEarlier(std::chrono::steady_clock::now());
        } else if (state == rtc::PeerConnection::State::Failed) {
            connected_ = false;
            if (!restartRequested_) {
                restartRequested_ = true;
                std::cout << "[WebRTC Client] Connection failed -> requesting restart" << std::endl;
                if (signalingSend_) {
                    signalingSend_(MakeSessionMessage("restart", signalingSessionId_).dump());
                }
            }
        }
    }));
}

void WebRTCClient::CheckAndSendFeedback() {
    auto now = std::chrono::steady_clock::now();
    auto elapsedFeedbackMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastFeedbackTime_).count();

    if (elapsedFeedbackMs >= 200) {
        uint32_t totalPackets = periodReceivedPackets_ + periodLostPackets_;
        networkMetrics_.lossRatePct = totalPackets > 0
            ? (static_cast<float>(periodLostPackets_) * 100.0f) / static_cast<float>(totalPackets)
            : 0.0f;
        const float instantMbps = (static_cast<float>(periodByteCount_) * 8.0f)
            / (static_cast<float>(elapsedFeedbackMs) * 1000.0f);
        if (networkMetrics_.bitrateMbps <= 0.01f) {
            networkMetrics_.bitrateMbps = instantMbps;
        } else {
            networkMetrics_.bitrateMbps = networkMetrics_.bitrateMbps * 0.7f + instantMbps * 0.3f;
        }

        if (auto control = controlChannel_.load(); control && control->isOpen()) {
            NetworkFeedbackMessage msg;
            msg.type = MessageType::NetworkFeedback;
            msg.receivedPackets = periodReceivedPackets_;
            msg.lostPackets = periodLostPackets_;
            msg.frameJitterMs = 0;

            const auto bytes = WriteProtocolMessage(msg);
            TrySendRtc(*control, rtc::binary(bytes.begin(), bytes.end()), "Send network feedback");
        }

        periodReceivedPackets_ = 0;
        periodLostPackets_ = 0;
        periodByteCount_ = 0;
        lastFeedbackTime_ = now;
    }
}

void WebRTCClient::OnRtpPacketReceived(const uint8_t* data, size_t size) {
    const auto receivedAt = std::chrono::steady_clock::now();
    if (!data || size < ProtocolLimits::RTP_HEADER_BYTES + 2 ||
        size > ProtocolLimits::RTP_HEADER_BYTES + ProtocolLimits::RTP_PAYLOAD_BYTES) return;

    if (watchdogResetRequested_.load(std::memory_order_relaxed) &&
        watchdogResetRequested_.exchange(false, std::memory_order_acquire)) {
        reorderBuffer_.clear();
        hasExpectedSeq_ = false;
        hasGapDetected_ = false;
        ClearVideoAssembly();
        BeginVideoRecovery(std::chrono::steady_clock::now());
    }

    periodReceivedPackets_++;
    periodByteCount_ += size;

    CheckAndSendFeedback();

    uint16_t seq = (static_cast<uint16_t>(data[2]) << 8) | static_cast<uint16_t>(data[3]);

    if (!hasExpectedSeq_) {
        nextExpectedSeq_ = seq;
        hasExpectedSeq_ = true;
    }

    if (SequenceLessThan(seq, nextExpectedSeq_)) {
        return;
    }

    auto [entry, inserted] = reorderBuffer_.try_emplace(seq);
    auto& packet = entry->second;
    packet.bytes.assign(data, data + size);
    if (inserted) {
        packet.receivedAt = receivedAt;
        packet.arrivedAhead = seq != nextExpectedSeq_;
        if (packet.arrivedAhead) ++networkMetrics_.reorderedTotal;
    }
    DrainReorderBuffer();
}

void WebRTCClient::DrainReorderBuffer() {
    auto now = std::chrono::steady_clock::now();

    while (!reorderBuffer_.empty()) {
        auto it = reorderBuffer_.begin();
        uint16_t seq = it->first;

        if (seq == nextExpectedSeq_) {
            ProcessOrderedPacket(it->second);
            nextExpectedSeq_ = static_cast<uint16_t>(nextExpectedSeq_ + 1);
            reorderBuffer_.erase(it);
            hasGapDetected_ = false;
        } else {
            bool forceFlush = false;

            if (reorderBuffer_.size() >= 16) {
                forceFlush = true;
            } else if (hasGapDetected_) {
                auto gapElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - gapDetectedTime_).count();
                if (gapElapsed >= kReorderTimeoutMs) {
                    forceFlush = true;
                }
            }

            if (forceFlush) {
                uint16_t lost = static_cast<uint16_t>(seq - nextExpectedSeq_);
                networkMetrics_.lostPacketsTotal += lost;
                periodLostPackets_ += lost;
                ClearVideoAssembly();
                assemblyState_ = AssemblyState::DiscardUntilMarker;
                BeginVideoRecovery(now);
                hasGapDetected_ = false;

                std::cerr << "[WebRTC RTP DROP] Lost " << lost << " packets! Waiting for IDR. Expected seq: "
                          << nextExpectedSeq_ << ", advancing to: " << seq
                          << " (Total lost: " << networkMetrics_.lostPacketsTotal << ")" << std::endl;

                ProcessOrderedPacket(it->second);
                nextExpectedSeq_ = static_cast<uint16_t>(seq + 1);
                reorderBuffer_.erase(it);
            } else {
                if (!hasGapDetected_) {
                    hasGapDetected_ = true;
                    gapDetectedTime_ = now;
                    SendNack(nextExpectedSeq_, static_cast<uint16_t>(seq - nextExpectedSeq_));
                }
                break;
            }
        }
    }
}

void WebRTCClient::ClearVideoAssembly() noexcept {
    assembledFrameBuffer_.clear();
    fuBuffer_.clear();
    assemblyState_ = AssemblyState::Empty;
    framePacketCount_ = 0;
    frameArrivals_.clear();
    networkMetrics_.rtp = {};
    frameHasIdr_ = false;
}

void WebRTCClient::DispatchAssembledFrame() {
    if (!fuBuffer_.empty()) {
        RejectCurrentVideoFrame();
        return;
    }
    if (assembledFrameBuffer_.empty() || !videoCallback_) {
        ClearVideoAssembly();
        return;
    }

    const bool waitingForIdr = videoInputState_ == VideoInputState::WaitingForIDR;
    Hevc::PictureSize pictureSize;
    if ((waitingForIdr || frameHasIdr_) && !hevcRecovery_.Prepare(assembledFrameBuffer_, pictureSize)) {
        if (waitingForIdr) {
            ClearVideoAssembly();
        } else {
            RejectCurrentVideoFrame();
        }
        return;
    }

    const bool sizeChanged = frameHasIdr_ && videoSize_ && *videoSize_ != pictureSize;
    if (sizeChanged && !waitingForIdr) {
        videoInputState_ = VideoInputState::WaitingForIDR;
        if (decoderResetCallback_) decoderResetCallback_();
    }

    const uint64_t captureTsUs = (static_cast<uint64_t>(currentFrameTimestamp_) * 100) / 9;
    const bool startsGeneration = waitingForIdr || sizeChanged;
    auto& rtp = networkMetrics_.rtp;
    if (!std::is_sorted(frameArrivals_.begin(), frameArrivals_.end())) {
        std::sort(frameArrivals_.begin(), frameArrivals_.end());
    }
    rtp.firstPacket = frameArrivals_.front();
    rtp.lastPacket = frameArrivals_.back();
    rtp.packetCount = frameArrivals_.size();
    for (size_t i = 1; i < frameArrivals_.size(); ++i) {
        const auto gap = frameArrivals_[i] - frameArrivals_[i - 1];
        rtp.maxPacketGapMs = (std::max)(rtp.maxPacketGapMs, std::chrono::duration<double, std::milli>(gap).count());
    }
    const auto result = videoCallback_(assembledFrameBuffer_, captureTsUs, networkMetrics_, startsGeneration);
    if (result != VideoSubmission::Queued) {
        BeginVideoRecovery(std::chrono::steady_clock::now());
        if (result == VideoSubmission::QueueFull) {
            std::cerr << "[WebRTC QUEUE DROP] Frame dropped -> waiting for IDR" << std::endl;
        }
    } else {
        RecordVideoProgress(startsGeneration);
        if (waitingForIdr || frameHasIdr_) videoSize_ = pictureSize;
        if (startsGeneration) {
            videoInputState_ = VideoInputState::Decoding;
            if (sizeChanged) {
                std::cout << "[WebRTC] Video size changed to " << pictureSize.width << 'x' << pictureSize.height
                          << " at RTP timestamp " << currentFrameTimestamp_ << std::endl;
            }
            std::cout << "[WebRTC] Complete IDR queued, resuming decode" << std::endl;
        }
    }
    ClearVideoAssembly();
}

void WebRTCClient::ProcessOrderedPacket(const BufferedPacket& packet) {
    const auto* data = packet.bytes.data();
    const auto size = packet.bytes.size();
    const bool marker = (data[1] & 0x80) != 0;
    const uint32_t rtpTimestamp = (static_cast<uint32_t>(data[4]) << 24) |
                                  (static_cast<uint32_t>(data[5]) << 16) |
                                  (static_cast<uint32_t>(data[6]) << 8) |
                                  static_cast<uint32_t>(data[7]);
    const uint8_t* payload = data + ProtocolLimits::RTP_HEADER_BYTES;
    const size_t payloadSize = size - ProtocolLimits::RTP_HEADER_BYTES;

    if (videoInputState_ != VideoInputState::WaitingForIDR && videoInputState_ != VideoInputState::Decoding) return;
    if (assemblyState_ == AssemblyState::DiscardUntilMarker) {
        if (marker) ClearVideoAssembly();
        return;
    }
    if (assemblyState_ == AssemblyState::RejectedTimestamp && rtpTimestamp == currentFrameTimestamp_) return;
    if (assemblyState_ == AssemblyState::Collecting && rtpTimestamp != currentFrameTimestamp_) {
        RejectCurrentVideoFrame();
    }
    currentFrameTimestamp_ = rtpTimestamp;
    assemblyState_ = AssemblyState::Collecting;

    const uint8_t nalType = Hevc::NalType(payload[0]);
    if (framePacketCount_ == ProtocolLimits::RTP_SEQUENCE_WINDOW || payloadSize < 3 ||
        (payload[0] & 0x81) != 0 || (payload[1] & 0xf8) != 0 || (payload[1] & 7) == 0) {
        RejectCurrentVideoFrame();
        return;
    }
    ++framePacketCount_;
    frameArrivals_.push_back(packet.receivedAt);
    if (packet.arrivedAhead) {
        const auto wait = std::chrono::steady_clock::now() - packet.receivedAt;
        auto& maxWait = networkMetrics_.rtp.reorderWaitMs;
        maxWait = (std::max)(maxWait, std::chrono::duration<double, std::milli>(wait).count());
    }

    if (nalType == Hevc::FU) {
        if (payloadSize < 4) {
            RejectCurrentVideoFrame();
            return;
        }

        const uint8_t fuHeader = payload[2];
        const bool start = (fuHeader & 0x80) != 0;
        const bool end = (fuHeader & 0x40) != 0;
        const uint8_t originalType = fuHeader & 0x3f;
        const auto header = static_cast<uint8_t>((payload[0] & 0x81) | (originalType << 1));
        if (originalType >= 48 || (start && end) || (marker && !end) ||
            start != fuBuffer_.empty()) {
            RejectCurrentVideoFrame();
            return;
        }

        if (start) {
            fuBuffer_.assign(Hevc::START_CODE.begin(), Hevc::START_CODE.end());
            fuBuffer_.push_back(header);
            fuBuffer_.push_back(payload[1]);
        } else if (fuBuffer_[Hevc::START_CODE.size()] != header ||
                   fuBuffer_[Hevc::START_CODE.size() + 1] != payload[1]) {
            RejectCurrentVideoFrame();
            return;
        }
        fuBuffer_.insert(fuBuffer_.end(), payload + 3, payload + payloadSize);
        if (end) {
            frameHasIdr_ = frameHasIdr_ || Hevc::IsIdr(originalType);
            assembledFrameBuffer_.insert(assembledFrameBuffer_.end(), fuBuffer_.begin(), fuBuffer_.end());
            fuBuffer_.clear();
        }
    } else {
        if (nalType >= 48 || !fuBuffer_.empty()) {
            RejectCurrentVideoFrame();
            return;
        }
        frameHasIdr_ = frameHasIdr_ || Hevc::IsIdr(nalType);
        assembledFrameBuffer_.insert(assembledFrameBuffer_.end(), Hevc::START_CODE.begin(), Hevc::START_CODE.end());
        assembledFrameBuffer_.insert(assembledFrameBuffer_.end(), payload, payload + payloadSize);
    }

    if (marker) DispatchAssembledFrame();
}

void WebRTCClient::RejectCurrentVideoFrame() {
    ClearVideoAssembly();
    assemblyState_ = AssemblyState::RejectedTimestamp;
    BeginVideoRecovery(std::chrono::steady_clock::now());
}

void WebRTCClient::BeginVideoRecovery(std::chrono::steady_clock::time_point now) {
    const auto previous = videoInputState_;
    videoInputState_ = VideoInputState::WaitingForIDR;
    hevcRecovery_ = {};
    {
        std::lock_guard lock(idrRequestMutex_);
        if (!idrRequest_.waiting) {
            idrRequest_.waiting = true;
            idrRequest_.urgent = true;
            sessionExecutor_.ScheduleEarlier(now);
        }
    }
    if (previous == VideoInputState::Decoding && decoderResetCallback_) decoderResetCallback_();
}

void WebRTCClient::Shutdown() noexcept {
    sessionExecutor_.Stop();
}

void WebRTCClient::CloseSession() noexcept {
    const auto session = session_.exchange(nullptr);
    if (session) session->Retire();
    sessionExecutor_.CancelDeadline();
    {
        std::lock_guard lock(idrRequestMutex_);
        idrRequest_ = {};
    }
    watchdogResetRequested_.store(false, std::memory_order_relaxed);
    videoInputState_ = VideoInputState::Stopped;
    if (session && decoderResetCallback_) decoderResetCallback_();
    connected_ = false;
    wlan_.Stop();
    hasRemoteDescription_ = false;
    restartRequested_ = false;
    signalingSessionId_.clear();
    pendingCandidates_.clear();

    reorderBuffer_.clear();
    hasExpectedSeq_ = false;
    nextExpectedSeq_ = 0;

    ClearVideoAssembly();
    hevcRecovery_ = {};
    videoSize_.reset();
    hasGapDetected_ = false;
    currentFrameTimestamp_ = 0;
    networkMetrics_ = {};
    periodReceivedPackets_ = 0;
    periodLostPackets_ = 0;
    periodByteCount_ = 0;
    lastFeedbackTime_ = std::chrono::steady_clock::now();

    CloseSessionTransport(std::move(videoTrack_));
    CloseSessionTransport(inputMotionChannel_.exchange(nullptr));
    CloseSessionTransport(inputStateChannel_.exchange(nullptr));
    CloseSessionTransport(std::move(audioChannel_));
    CloseSessionTransport(std::move(cursorChannel_));
    CloseSessionTransport(controlChannel_.exchange(nullptr));
    CloseSessionTransport(std::move(pc_));
}

void WebRTCClient::ProcessSignalingMessage(const std::string& msg) {
    sessionExecutor_.Bind([this](std::string message) { HandleSignalingMessage(message); })(msg);
}

void WebRTCClient::OnSignalingDisconnected() {
    sessionExecutor_.Bind([this] {
        signalingClosed_ = true;
        CloseSession();
    })();
}

void WebRTCClient::HandleSignalingMessage(const std::string& msg) {
    if (signalingClosed_) return;
    try {
        const auto data = ParseSignalingMessage(msg);
        const auto* type = FindSignalingString(data, "type");
        if (!type) return;

        if (*type == "protocol_error") {
            std::cerr << "[WebRTC Client] Signaling rejected the protocol version or stream profile" << std::endl;
            CloseSession();
            return;
        }
        if (!UsesSupportedProtocol(data)) {
            if (*type == "start_session" || *type == "offer") {
                std::cerr << "[WebRTC Client] Unsupported signaling protocol version" << std::endl;
            }
            return;
        }
        const auto* sessionId = FindSignalingSessionId(data);
        if (!sessionId) return;

        if (*type == "start_session") {
            if (!UsesSupportedProfile(data)) {
                std::cerr << "[WebRTC Client] Unsupported stream profile" << std::endl;
                return;
            }
            if (*sessionId == signalingSessionId_) return;
            CloseSession();
            signalingSessionId_ = *sessionId;
        } else if (*sessionId != signalingSessionId_) {
            return;
        } else if (*type == "end_session") {
            CloseSession();
        } else if (*type == "offer" && !hasRemoteDescription_) {
            const auto* sdp = FindSignalingString(data, "sdp");
            if (!sdp || sdp->empty()) return;
            rtc::Description offer(*sdp, *type);
            if (!offer.hasAudioOrVideo()) return;
            std::cout << "[WebRTC Client] Received Offer -> Setting Remote Description" << std::endl;
            try {
                if (!pc_) {
                    RecreatePeerConnection();
                }
                pc_->setRemoteDescription(std::move(offer));
            } catch (...) {
                CloseSession();
                throw;
            }
            hasRemoteDescription_ = true;
            ApplyPendingIceCandidates(*pc_, pendingCandidates_);
        } else if (*type == "ice_candidate") {
            const auto* value = FindSignalingString(data, "candidate");
            const auto* mid = FindSignalingString(data, "sdpMid");
            if (!value || value->empty() || !mid) return;

            rtc::Candidate candidate(*value, *mid);
            if (hasRemoteDescription_) {
                pc_->addRemoteCandidate(std::move(candidate));
            } else if (pendingCandidates_.size() < SessionExecutor::MAX_PENDING_OPERATIONS) {
                pendingCandidates_.push_back(std::move(candidate));
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[WebRTC Client] Signaling Error: " << e.what() << std::endl;
    }
}

void WebRTCClient::SendInputData(const uint8_t* data, size_t size) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !data || size == 0) return;
    const auto stream = InputProtocol::StreamFor(static_cast<MessageType>(data[0]));
    if (!stream) return;
    const bool state = *stream == InputProtocol::Stream::State;
    const auto input = state ? inputStateChannel_.load() : inputMotionChannel_.load();
    if (!input || !input->isOpen()) return;

    try {
        rtc::binary payload(
            reinterpret_cast<const std::byte*>(data),
            reinterpret_cast<const std::byte*>(data + size)
        );
        if (TrySendRtc(*input, std::move(payload), "Send input") != RtcSendResult::Failed) return;
    } catch (const std::exception& error) {
        ReportRtcSendFailure("Allocate input message", error);
    }
    if (state) CloseSessionTransport(input);
}

void WebRTCClient::SendClientConfig(const ClientConfigMessage& config) {
    sessionExecutor_.Bind([this](ClientConfigMessage value) { ApplyClientConfig(value); })(config);
}

void WebRTCClient::ApplyClientConfig(const ClientConfigMessage& config) {
    pendingConfig_ = config;
    hasPendingConfig_ = true;

    if (auto control = controlChannel_.load(); control && control->isOpen()) {
        const auto bytes = WriteProtocolMessage(config);
        if (TrySendRtc(*control, rtc::binary(bytes.begin(), bytes.end()), "Send client configuration") == RtcSendResult::Sent) {
            std::cout << "[WebRTC Client] Sent ClientConfig: "
                      << config.width << "x" << config.height
                      << " @" << config.refreshRate << "Hz, Max Bitrate: "
                      << config.maxBitrateKbps << " kbps" << std::endl;
        }
    }
}

void WebRTCClient::SendNack(uint16_t firstSeq, uint16_t count) {
    auto control = controlChannel_.load();
    if (!control || !control->isOpen() || count == 0) return;
    NackMessage msg;
    msg.type = MessageType::NackRequest;
    msg.firstSeq = firstSeq;
    msg.count = (std::min)(count, ProtocolLimits::NACK_PACKETS);
    const auto bytes = WriteProtocolMessage(msg);
    if (TrySendRtc(*control, rtc::binary(bytes.begin(), bytes.end()), "Send NACK") != RtcSendResult::Failed) {
        ++networkMetrics_.nackTotal;
    }
}

void WebRTCClient::RecordVideoProgress(bool startsGeneration) {
    std::lock_guard lock(idrRequestMutex_);
    idrRequest_.lastFrame = std::chrono::steady_clock::now();
    if (startsGeneration) {
        idrRequest_.waiting = false;
        watchdogResetRequested_.store(false, std::memory_order_relaxed);
    }
}

void WebRTCClient::OnIdrDeadline() {
    if (!session_.load()) return;

    const auto now = std::chrono::steady_clock::now();
    bool watchdogExpired = false;
    {
        std::lock_guard lock(idrRequestMutex_);
        if (!idrRequest_.waiting) {
            const auto deadline = idrRequest_.lastFrame + VIDEO_WATCHDOG_INTERVAL;
            if (now < deadline) {
                sessionExecutor_.ScheduleEarlier(deadline);
                return;
            }
            idrRequest_.waiting = true;
            idrRequest_.urgent = true;
            watchdogResetRequested_.store(true, std::memory_order_release);
            watchdogExpired = true;
        }

        const auto deadline = idrRequest_.urgent ?
            idrRequest_.lastAttempt + IDR_MIN_INTERVAL : idrRequest_.retryAt;
        if (now < deadline) {
            sessionExecutor_.ScheduleEarlier(deadline);
            return;
        }
        if (idrRequest_.urgent) idrRequest_.retryInterval = IDR_MIN_INTERVAL;
        idrRequest_.urgent = false;
        idrRequest_.lastAttempt = now;
    }
    if (watchdogExpired) std::cerr << "[WebRTC] Video watchdog expired, requesting IDR" << std::endl;

    bool queued = false;
    if (auto control = controlChannel_.load(); control && control->isOpen()) {
        ControlCommandMessage msg;
        msg.command = ControlCommandType::RequestIDR;
        const auto bytes = WriteProtocolMessage(msg);
        queued = TrySendRtc(*control, rtc::binary(bytes.begin(), bytes.end()), "Request IDR") != RtcSendResult::Failed;
    }

    std::lock_guard lock(idrRequestMutex_);
    if (!idrRequest_.waiting) {
        sessionExecutor_.ScheduleEarlier(idrRequest_.lastFrame + VIDEO_WATCHDOG_INTERVAL);
        return;
    }
    if (idrRequest_.urgent) {
        sessionExecutor_.ScheduleEarlier(idrRequest_.lastAttempt + IDR_MIN_INTERVAL);
        return;
    }
    idrRequest_.retryAt = now + (queued ? idrRequest_.retryInterval : IDR_MIN_INTERVAL);
    if (queued) {
        idrRequest_.retryInterval = (std::min)(idrRequest_.retryInterval * 2, IDR_MAX_RETRY_INTERVAL);
    }
    sessionExecutor_.ScheduleEarlier(idrRequest_.retryAt);
}
