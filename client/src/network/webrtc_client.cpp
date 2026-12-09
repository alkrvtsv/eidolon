#include "network/webrtc_client.h"
#include <nlohmann/json.hpp>
#include <cstring>
#include <iostream>

using json = nlohmann::json;

WebRTCClient::WebRTCClient() {
    lastFeedbackTime_ = std::chrono::steady_clock::now();
    lastBitrateCalcTime_ = std::chrono::steady_clock::now();
}

WebRTCClient::~WebRTCClient() noexcept {
    Shutdown();
}

bool WebRTCClient::Initialize() {
    Shutdown();
    sessionExecutor_.Start([this] { CloseSession(); });
    return true;
}

void WebRTCClient::RecreatePeerConnection() {
    rtc::Configuration config;
    config.enableIceTcp = false;

    pc_ = std::make_shared<rtc::PeerConnection>(config);
    auto session = std::make_shared<SessionGate>();
    session_.store(session);

    pc_->onLocalDescription(sessionExecutor_.Bind(session, [this](rtc::Description desc) {
        std::cout << "[WebRTC Client] Local Description (" << desc.typeString() << ") -> Signaling" << std::endl;
        if (signalingSend_) {
            json msg = { {"type", desc.typeString()}, {"sdp", std::string(desc)} };
            signalingSend_(msg.dump());
        }
    }));

    pc_->onLocalCandidate(sessionExecutor_.Bind(session, [this](rtc::Candidate cand) {
        if (signalingSend_) {
            json msg = { {"type", "ice_candidate"}, {"candidate", cand.candidate()}, {"sdpMid", cand.mid()} };
            signalingSend_(msg.dump());
        }
    }));

    const auto weakSession = std::weak_ptr(session);
    pc_->onTrack(sessionExecutor_.Bind(session, [this, weakSession](std::shared_ptr<rtc::Track> track) {
        if (videoTrack_) return;
        std::cout << "[WebRTC Client] Inbound Track: " << track->description().type() << std::endl;
        videoTrack_ = std::move(track);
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

        if (label == "input" && !inputChannel_.load()) {
            inputChannel_.store(dc);
        } else if (label == "audio" && !audioChannel_) {
            audioChannel_ = dc;
            audioChannel_->onMessage(SessionGate::Guard(session, [this](std::variant<rtc::binary, std::string> data) {
                if (std::holds_alternative<rtc::binary>(data) && audioCallback_) {
                    const auto& bin = std::get<rtc::binary>(data);
                    audioCallback_(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());
                }
            }));
        } else if (label == "cursor" && !cursorChannel_) {
            cursorChannel_ = dc;
            cursorChannel_->onMessage(SessionGate::Guard(session, [this](std::variant<rtc::binary, std::string> data) {
                if (std::holds_alternative<rtc::binary>(data)) {
                    const auto& bin = std::get<rtc::binary>(data);
                    if (bin.size() >= sizeof(MessageType)) {
                        auto type = *reinterpret_cast<const MessageType*>(bin.data());
                        if (type == MessageType::CursorPosition && bin.size() >= sizeof(CursorPositionMessage) && cursorPositionCallback_) {
                            const auto* pos = reinterpret_cast<const CursorPositionMessage*>(bin.data());
                            cursorPositionCallback_(*pos);
                        } else if (type == MessageType::CursorShape && bin.size() >= sizeof(CursorShapeMessage) && cursorShapeCallback_) {
                            const auto* shape = reinterpret_cast<const CursorShapeMessage*>(bin.data());
                            const uint8_t* shapeData = reinterpret_cast<const uint8_t*>(bin.data()) + sizeof(CursorShapeMessage);
                            cursorShapeCallback_(*shape, shapeData);
                        }
                    }
                }
            }));
        } else if (label == "control" && !controlChannel_.load()) {
            controlChannel_.store(dc);
            dc->onOpen(sessionExecutor_.Bind(session, [this]() {
                if (hasPendingConfig_) {
                    ApplyClientConfig(pendingConfig_);
                }
                RequestIDR();
            }));
        }
    }));

    pc_->onStateChange(sessionExecutor_.Bind(session, [this](rtc::PeerConnection::State state) {
        std::cout << "[WebRTC Client] State: " << state << std::endl;
        connected_ = (state == rtc::PeerConnection::State::Connected);

        if (connected_) {
            restartRequested_ = false;
            if (hasPendingConfig_) {
                ApplyClientConfig(pendingConfig_);
            }
            RequestIDR();
        } else if (state == rtc::PeerConnection::State::Failed) {
            connected_ = false;
            if (!restartRequested_) {
                restartRequested_ = true;
                std::cout << "[WebRTC Client] Connection failed -> requesting restart" << std::endl;
                if (signalingSend_) {
                    json restartMsg = { {"type", "restart"} };
                    signalingSend_(restartMsg.dump());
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
        if (totalPackets > 0) {
            recentLossRatePct_.store(
                (static_cast<float>(periodLostPackets_) * 100.0f) / static_cast<float>(totalPackets),
                std::memory_order_relaxed
            );
        } else {
            recentLossRatePct_.store(0.0f, std::memory_order_relaxed);
        }

        if (auto control = controlChannel_.load(); control && control->isOpen()) {
            NetworkFeedbackMessage msg;
            msg.type = MessageType::NetworkFeedback;
            msg.receivedPackets = periodReceivedPackets_;
            msg.lostPackets = periodLostPackets_;
            msg.frameJitterMs = 0;

            rtc::binary payload(
                reinterpret_cast<const std::byte*>(&msg),
                reinterpret_cast<const std::byte*>(&msg) + sizeof(NetworkFeedbackMessage)
            );
            control->send(std::move(payload));
        }

        periodReceivedPackets_ = 0;
        periodLostPackets_ = 0;
        lastFeedbackTime_ = now;
    }

    auto elapsedBitrateMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastBitrateCalcTime_).count();
    if (elapsedBitrateMs >= 200) {
        float instantMbps = (static_cast<float>(periodByteCount_ * 8)) / (static_cast<float>(elapsedBitrateMs) * 1000.0f);
        float currentSmoothed = incomingBitrateMbps_.load(std::memory_order_relaxed);

        if (currentSmoothed <= 0.01f) {
            incomingBitrateMbps_.store(instantMbps, std::memory_order_relaxed);
        } else {
            float smoothed = (currentSmoothed * 0.7f) + (instantMbps * 0.3f);
            incomingBitrateMbps_.store(smoothed, std::memory_order_relaxed);
        }

        periodByteCount_ = 0;
        lastBitrateCalcTime_ = now;
    }
}

void WebRTCClient::OnRtpPacketReceived(const uint8_t* data, size_t size) {
    if (!data || size < 12) return;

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

    reorderBuffer_[seq].assign(data, data + size);
    DrainReorderBuffer();
}

void WebRTCClient::DrainReorderBuffer() {
    auto now = std::chrono::steady_clock::now();

    while (!reorderBuffer_.empty()) {
        auto it = reorderBuffer_.begin();
        uint16_t seq = it->first;

        if (seq == nextExpectedSeq_) {
            ProcessOrderedPacket(it->second.data(), it->second.size());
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
                lostPacketCount_ += lost;
                periodLostPackets_ += lost;
                isFrameCorrupted_ = true;
                waitingForIDR_ = true;
                waitingForIDRSince_ = now;
                receivedSpsPps_ = false;
                fuBuffer_.clear();
                hasGapDetected_ = false;

                if (onWaitingForIDR_) {
                    onWaitingForIDR_();
                }

                std::cerr << "[WebRTC RTP DROP] Lost " << lost << " packets! Waiting for IDR. Expected seq: "
                          << nextExpectedSeq_ << ", advancing to: " << seq
                          << " (Total lost: " << GetTotalLostPackets() << ")" << std::endl;

                auto idrElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastIdrRequestTime_).count();
                if (idrElapsed >= 150) {
                    lastIdrRequestTime_ = now;
                    RequestIDR();
                }

                ProcessOrderedPacket(it->second.data(), it->second.size());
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

void WebRTCClient::DispatchAssembledFrame() {
    if (!assembledFrameBuffer_.empty() && !isFrameCorrupted_) {
        if (waitingForIDR_) {
            if (ContainsKeyframeNal()) {
                waitingForIDR_ = false;
                std::cout << "[WebRTC] IDR received, resuming decode" << std::endl;
            } else {
                auto now = std::chrono::steady_clock::now();
                auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - waitingForIDRSince_).count();
                if (waitMs >= kIdrWaitSafetyMs) {
                    waitingForIDRSince_ = now;
                    RequestIDR();
                }
                assembledFrameBuffer_.clear();
                fuBuffer_.clear();
                hasFrameData_ = false;
                return;
            }
        }

        if (!receivedSpsPps_) {
            const uint8_t* buf = assembledFrameBuffer_.data();
            size_t bufSize = assembledFrameBuffer_.size();
            for (size_t i = 0; i + 4 < bufSize; ++i) {
                if (buf[i] == 0 && buf[i + 1] == 0 && ((buf[i + 2] == 1) || (buf[i + 2] == 0 && buf[i + 3] == 1))) {
                    size_t typeIdx = (buf[i + 2] == 1) ? (i + 3) : (i + 4);
                    if (typeIdx < bufSize) {
                        uint8_t nType = (buf[typeIdx] >> 1) & 0x3F;
                        if (nType == 32 || nType == 33 || nType == 34) {
                            receivedSpsPps_ = true;
                            break;
                        }
                    }
                }
            }
        }

        if (receivedSpsPps_ && videoCallback_) {
            uint64_t captureTsUs = (static_cast<uint64_t>(currentFrameTimestamp_) * 100) / 9;
            videoCallback_(assembledFrameBuffer_.data(), assembledFrameBuffer_.size(), captureTsUs);
        }
    }

    assembledFrameBuffer_.clear();
    fuBuffer_.clear();
    hasFrameData_ = false;
    isFrameCorrupted_ = false;
}

void WebRTCClient::ProcessOrderedPacket(const uint8_t* data, size_t size) {
    if (!data || size < 12) return;

    bool marker = (data[1] & 0x80) != 0;
    uint32_t rtpTimestamp = (static_cast<uint32_t>(data[4]) << 24) |
                            (static_cast<uint32_t>(data[5]) << 16) |
                            (static_cast<uint32_t>(data[6]) << 8) |
                            static_cast<uint32_t>(data[7]);

    const uint8_t* payload = data + 12;
    size_t payloadSize = size - 12;
    if (payloadSize == 0) return;

    if (hasFrameData_ && rtpTimestamp != currentFrameTimestamp_) {
        DispatchAssembledFrame();
    }

    currentFrameTimestamp_ = rtpTimestamp;
    hasFrameData_ = true;

    if (isFrameCorrupted_) {
        if (marker) {
            DispatchAssembledFrame();
        }
        return;
    }

    uint8_t nalType = (payload[0] >> 1) & 0x3F;

    if (nalType == 49) {
        if (payloadSize < 3) return;
        uint8_t payloadHdr0 = payload[0];
        uint8_t payloadHdr1 = payload[1];
        uint8_t fuHeader = payload[2];
        bool isStart = (fuHeader & 0x80) != 0;
        bool isEnd = (fuHeader & 0x40) != 0;
        uint8_t originalNalType = fuHeader & 0x3F;

        if (isStart) {
            fuBuffer_.clear();
            fuBuffer_.push_back(0);
            fuBuffer_.push_back(0);
            fuBuffer_.push_back(0);
            fuBuffer_.push_back(1);
            uint8_t reconstructedHdr0 = (payloadHdr0 & 0x81) | (originalNalType << 1);
            uint8_t reconstructedHdr1 = payloadHdr1;
            fuBuffer_.push_back(reconstructedHdr0);
            fuBuffer_.push_back(reconstructedHdr1);
        }

        if (!fuBuffer_.empty()) {
            fuBuffer_.insert(fuBuffer_.end(), payload + 3, payload + payloadSize);
            if (isEnd) {
                assembledFrameBuffer_.insert(assembledFrameBuffer_.end(), fuBuffer_.begin(), fuBuffer_.end());
                fuBuffer_.clear();
            }
        }
    } else {
        assembledFrameBuffer_.push_back(0);
        assembledFrameBuffer_.push_back(0);
        assembledFrameBuffer_.push_back(0);
        assembledFrameBuffer_.push_back(1);
        assembledFrameBuffer_.insert(assembledFrameBuffer_.end(), payload, payload + payloadSize);
    }

    if (marker) {
        DispatchAssembledFrame();
    }
}

bool WebRTCClient::ContainsKeyframeNal() const {
    const uint8_t* buf = assembledFrameBuffer_.data();
    size_t bufSize = assembledFrameBuffer_.size();
    for (size_t i = 0; i + 4 < bufSize; ++i) {
        if (buf[i] == 0 && buf[i + 1] == 0 && ((buf[i + 2] == 1) || (buf[i + 2] == 0 && buf[i + 3] == 1))) {
            size_t typeIdx = (buf[i + 2] == 1) ? (i + 3) : (i + 4);
            if (typeIdx < bufSize) {
                uint8_t nType = (buf[typeIdx] >> 1) & 0x3F;
                if (nType == 19 || nType == 20 || nType == 32 || nType == 33 || nType == 34) {
                    return true;
                }
            }
        }
    }
    return false;
}

void WebRTCClient::Shutdown() noexcept {
    sessionExecutor_.Stop();
}

void WebRTCClient::CloseSession() noexcept {
    if (auto session = session_.exchange(nullptr)) {
        session->Retire();
        if (onWaitingForIDR_) {
            onWaitingForIDR_();
        }
    }
    connected_ = false;
    hasRemoteDescription_ = false;
    restartRequested_ = false;
    pendingCandidates_.clear();

    reorderBuffer_.clear();
    hasExpectedSeq_ = false;
    nextExpectedSeq_ = 0;

    assembledFrameBuffer_.clear();
    fuBuffer_.clear();
    hasFrameData_ = false;
    receivedSpsPps_ = false;
    isFrameCorrupted_ = false;
    waitingForIDR_ = false;
    hasGapDetected_ = false;
    currentFrameTimestamp_ = 0;
    lostPacketCount_ = 0;
    periodReceivedPackets_ = 0;
    periodLostPackets_ = 0;
    periodByteCount_ = 0;
    incomingBitrateMbps_.store(0.0f, std::memory_order_relaxed);
    recentLossRatePct_.store(0.0f, std::memory_order_relaxed);

    CloseSessionTransport(std::move(videoTrack_));
    CloseSessionTransport(inputChannel_.exchange(nullptr));
    CloseSessionTransport(std::move(audioChannel_));
    CloseSessionTransport(std::move(cursorChannel_));
    CloseSessionTransport(controlChannel_.exchange(nullptr));
    CloseSessionTransport(std::move(pc_));
}

void WebRTCClient::ProcessSignalingMessage(const std::string& msg) {
    sessionExecutor_.Bind([this](std::string message) { HandleSignalingMessage(message); })(msg);
}

void WebRTCClient::HandleSignalingMessage(const std::string& msg) {
    try {
        auto data = json::parse(msg);
        std::string type = data.value("type", "");

        if (type == "offer") {
            std::cout << "[WebRTC Client] Received Offer -> Setting Remote Description" << std::endl;
            if (hasRemoteDescription_) {
                std::cout << "[WebRTC Client] Recreating PC for new session" << std::endl;
                CloseSession();
            }
            if (!pc_) {
                RecreatePeerConnection();
            }
            pc_->setRemoteDescription(rtc::Description(data["sdp"], type));
            hasRemoteDescription_ = true;

            for (const auto& [cand, mid] : pendingCandidates_) {
                pc_->addRemoteCandidate(rtc::Candidate(cand, mid));
            }
            pendingCandidates_.clear();
        } else if (type == "ice_candidate") {
            std::string cand = data["candidate"];
            std::string mid = data["sdpMid"];

            if (hasRemoteDescription_) {
                pc_->addRemoteCandidate(rtc::Candidate(cand, mid));
            } else {
                pendingCandidates_.emplace_back(cand, mid);
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[WebRTC Client] Signaling Error: " << e.what() << std::endl;
        if (!hasRemoteDescription_) {
            CloseSession();
        }
    }
}

void WebRTCClient::SendInputData(const uint8_t* data, size_t size) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !data || size == 0) return;
    if (auto input = inputChannel_.load(); input && input->isOpen()) {
        rtc::binary payload(
            reinterpret_cast<const std::byte*>(data),
            reinterpret_cast<const std::byte*>(data + size)
        );
        input->send(std::move(payload));
    }
}

void WebRTCClient::SendClientConfig(const ClientConfigMessage& config) {
    sessionExecutor_.Bind([this](ClientConfigMessage value) { ApplyClientConfig(value); })(config);
}

void WebRTCClient::ApplyClientConfig(const ClientConfigMessage& config) {
    pendingConfig_ = config;
    hasPendingConfig_ = true;

    if (auto control = controlChannel_.load(); control && control->isOpen()) {
        rtc::binary payload(
            reinterpret_cast<const std::byte*>(&config),
            reinterpret_cast<const std::byte*>(&config) + sizeof(ClientConfigMessage)
        );
        control->send(std::move(payload));
        std::cout << "[WebRTC Client] Sent ClientConfig: "
                  << config.width << "x" << config.height
                  << " @" << config.refreshRate << "Hz, Max Bitrate: "
                  << config.maxBitrateKbps << " kbps" << std::endl;
    }
}

void WebRTCClient::SendNack(uint16_t firstSeq, uint16_t count) {
    auto control = controlChannel_.load();
    if (!control || !control->isOpen()) return;
    NackMessage msg;
    msg.type = MessageType::NackRequest;
    msg.firstSeq = firstSeq;
    msg.count = count;
    rtc::binary payload(
        reinterpret_cast<const std::byte*>(&msg),
        reinterpret_cast<const std::byte*>(&msg) + sizeof(NackMessage)
    );
    control->send(std::move(payload));
}

void WebRTCClient::NotifyFrameDropped() {
    waitingForIDR_ = true;
    waitingForIDRSince_ = std::chrono::steady_clock::now();
    receivedSpsPps_ = false;
    isFrameCorrupted_ = true;
    std::cerr << "[WebRTC QUEUE DROP] Frame dropped -> waiting for IDR" << std::endl;
    RequestIDR();
}

void WebRTCClient::RequestIDR() {
    if (auto control = controlChannel_.load(); control && control->isOpen()) {
        ControlCommandMessage msg;
        msg.command = ControlCommandType::RequestIDR;
        rtc::binary payload(
            reinterpret_cast<const std::byte*>(&msg),
            reinterpret_cast<const std::byte*>(&msg) + sizeof(ControlCommandMessage)
        );
        control->send(std::move(payload));
    }
}
