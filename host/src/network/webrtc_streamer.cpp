#include "network/webrtc_streamer.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstring>
#include <iostream>
#include <windows.h>

using json = nlohmann::json;

WebRTCStreamer::WebRTCStreamer() {
    rtpPacketBuffer_.resize(1500);
    lastBitrateIncreaseTime_ = std::chrono::steady_clock::now();
}

WebRTCStreamer::~WebRTCStreamer() noexcept {
    Shutdown();
}

bool WebRTCStreamer::Initialize() {
    sessionExecutor_.Start([this] { CloseSession(); });
    return true;
}

void WebRTCStreamer::CreatePeerConnection() {
    CloseSession();
    auto session = std::make_shared<SessionGate>();

    rtc::Configuration config;
    config.enableIceTcp = false;

    pc_ = std::make_shared<rtc::PeerConnection>(config);
    session_.store(session);

    pc_->onLocalDescription(sessionExecutor_.Bind(session, [this](rtc::Description desc) {
        std::cout << "[WebRTC Host] Local Description (" << desc.typeString() << ") -> Signaling" << std::endl;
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

    pc_->onStateChange(sessionExecutor_.Bind(session, [this](rtc::PeerConnection::State state) {
        std::cout << "[WebRTC Host] State: " << state << std::endl;
        SetPeerConnected(state == rtc::PeerConnection::State::Connected);
        if (peerConnected_ && controlCallback_) {
            controlCallback_(ControlCommandType::RequestIDR);
        }
    }));

    rtc::Description::Video media("video", rtc::Description::Direction::SendOnly);
    media.addH265Codec(96);
    media.addSSRC(rtpSsrc_, "video-stream");
    videoTrack_ = pc_->addTrack(media);

    SetupDataChannels(session);
}

void WebRTCStreamer::SetPeerConnected(bool connected) {
    std::lock_guard lock(inputMutex_);
    const bool wasConnected = peerConnected_.exchange(connected);
    if (wasConnected && !connected && inputResetCallback_) {
        inputResetCallback_();
    }
}

void WebRTCStreamer::OnNetworkFeedback(const NetworkFeedbackMessage& fb) {
    uint32_t totalPackets = fb.receivedPackets + fb.lostPackets;
    if (totalPackets == 0) return;

    float lossRate = static_cast<float>(fb.lostPackets) / static_cast<float>(totalPackets);
    auto now = std::chrono::steady_clock::now();

    if (lossRate > 0.05f) {
        uint32_t newBitrate = static_cast<uint32_t>(currentBitrateBps_ * 0.85f);
        newBitrate = (std::max)(newBitrate, kMinBitrateBps);

        if (newBitrate != currentBitrateBps_) {
            currentBitrateBps_ = newBitrate;
            lastBitrateIncreaseTime_ = now;
            std::cout << "[BWE] Congestion detected (Loss: " << static_cast<int>(lossRate * 100.0f)
                      << "%). Reduced Bitrate to: " << (currentBitrateBps_ / 1000) << " kbps" << std::endl;
            if (bitrateChangeCallback_) {
                bitrateChangeCallback_(currentBitrateBps_);
            }
        }
    } else if (lossRate == 0.0f && currentBitrateBps_ < maxBitrateBps_) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastBitrateIncreaseTime_).count() >= 500) {
            uint32_t newBitrate = (std::min)(currentBitrateBps_ + 1'000'000, maxBitrateBps_);
            if (newBitrate != currentBitrateBps_) {
                currentBitrateBps_ = newBitrate;
                lastBitrateIncreaseTime_ = now;
                std::cout << "[BWE] Channel stable. Increased Bitrate to: "
                          << (currentBitrateBps_ / 1000) << " kbps" << std::endl;
                if (bitrateChangeCallback_) {
                    bitrateChangeCallback_(currentBitrateBps_);
                }
            }
        }
    }
}

void WebRTCStreamer::SetupDataChannels(const std::shared_ptr<SessionGate>& session) {
    rtc::DataChannelInit inputInit;
    inputInit.reliability.unordered = true;
    inputInit.reliability.maxRetransmits = 0;
    inputChannel_ = pc_->createDataChannel("input", inputInit);

    inputChannel_->onMessage(SessionGate::Guard(session, [this](std::variant<rtc::binary, std::string> data) {
        std::lock_guard lock(inputMutex_);
        if (peerConnected_ && std::holds_alternative<rtc::binary>(data) && inputCallback_) {
            const auto& bin = std::get<rtc::binary>(data);
            inputCallback_(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());
        }
    }));

    rtc::DataChannelInit audioInit;
    audioInit.reliability.unordered = true;
    audioInit.reliability.maxPacketLifeTime = std::chrono::milliseconds(100);
    audioChannel_ = pc_->createDataChannel("audio", audioInit);

    rtc::DataChannelInit cursorInit;
    cursorInit.reliability.unordered = false;
    cursorChannel_ = pc_->createDataChannel("cursor", cursorInit);

    rtc::DataChannelInit controlInit;
    controlInit.reliability.unordered = false;
    controlChannel_ = pc_->createDataChannel("control", controlInit);

    controlChannel_->onMessage(sessionExecutor_.Bind(session, [this](std::variant<rtc::binary, std::string> data) {
        if (std::holds_alternative<rtc::binary>(data)) {
            const auto& bin = std::get<rtc::binary>(data);
            if (bin.size() >= sizeof(MessageType)) {
                auto type = *reinterpret_cast<const MessageType*>(bin.data());
                if (type == MessageType::ControlCommand && bin.size() >= sizeof(ControlCommandMessage)) {
                    const auto* cmd = reinterpret_cast<const ControlCommandMessage*>(bin.data());
                    if (controlCallback_) {
                        controlCallback_(cmd->command);
                    }
                } else if (type == MessageType::ClientConfig && bin.size() >= sizeof(ClientConfigMessage)) {
                    const auto* cfg = reinterpret_cast<const ClientConfigMessage*>(bin.data());
                    if (cfg->maxBitrateKbps > 0) {
                        maxBitrateBps_ = cfg->maxBitrateKbps * 1000;
                        currentBitrateBps_ = (std::min)(currentBitrateBps_, maxBitrateBps_);
                    }
                    if (clientConfigCallback_) {
                        clientConfigCallback_(*cfg);
                    }
                } else if (type == MessageType::NetworkFeedback && bin.size() >= sizeof(NetworkFeedbackMessage)) {
                    const auto* fb = reinterpret_cast<const NetworkFeedbackMessage*>(bin.data());
                    OnNetworkFeedback(*fb);
                } else if (type == MessageType::NackRequest && bin.size() >= sizeof(NackMessage)) {
                    const auto* nack = reinterpret_cast<const NackMessage*>(bin.data());
                    RetransmitPackets(*nack);
                }
            }
        }
    }));
}

void WebRTCStreamer::Shutdown() noexcept {
    sessionExecutor_.Stop();
}

void WebRTCStreamer::CloseSession() noexcept {
    SetPeerConnected(false);
    if (auto session = session_.exchange(nullptr)) {
        session->Retire();
    }
    hasRemoteDescription_ = false;
    pendingCandidates_.clear();
    retransmitBuffer_.clear();

    CloseSessionTransport(std::move(videoTrack_));
    CloseSessionTransport(std::move(inputChannel_));
    CloseSessionTransport(std::move(audioChannel_));
    CloseSessionTransport(std::move(cursorChannel_));
    CloseSessionTransport(std::move(controlChannel_));
    CloseSessionTransport(std::move(pc_));
}

void WebRTCStreamer::ProcessSignalingMessage(const std::string& msg) {
    sessionExecutor_.Bind([this](std::string message) { HandleSignalingMessage(message); })(msg);
}

void WebRTCStreamer::HandleSignalingMessage(const std::string& msg) {
    try {
        auto data = json::parse(msg);
        std::string type = data.value("type", "");

        if (type == "start_session" || type == "restart") {
            std::cout << "[WebRTC Host] " << type << " -> Starting session" << std::endl;
            CreatePeerConnection();
        } else if (type == "answer" && pc_) {
            std::cout << "[WebRTC Host] Setting remote Answer" << std::endl;
            pc_->setRemoteDescription(rtc::Description(data["sdp"], type));
            hasRemoteDescription_ = true;

            for (const auto& [cand, mid] : pendingCandidates_) {
                pc_->addRemoteCandidate(rtc::Candidate(cand, mid));
            }
            pendingCandidates_.clear();
        } else if (type == "ice_candidate" && pc_) {
            std::string cand = data["candidate"];
            std::string mid = data["sdpMid"];

            if (hasRemoteDescription_) {
                pc_->addRemoteCandidate(rtc::Candidate(cand, mid));
            } else {
                pendingCandidates_.emplace_back(cand, mid);
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[WebRTC Host] Signaling Error: " << e.what() << std::endl;
        if (!hasRemoteDescription_) {
            CloseSession();
        }
    }
}

void WebRTCStreamer::SendRtpPacket(const uint8_t* payload, size_t payloadSize, bool marker, uint32_t rtpTimestamp) {
    if (!videoTrack_ || !videoTrack_->isOpen()) return;

    size_t packetSize = 12 + payloadSize;
    if (rtpPacketBuffer_.size() < packetSize) {
        rtpPacketBuffer_.resize(packetSize);
    }

    uint8_t* rtp = rtpPacketBuffer_.data();
    rtp[0] = 0x80;
    rtp[1] = static_cast<uint8_t>((marker ? 0x80 : 0x00) | (96 & 0x7F));
    rtp[2] = static_cast<uint8_t>((rtpSequenceNumber_ >> 8) & 0xFF);
    rtp[3] = static_cast<uint8_t>(rtpSequenceNumber_ & 0xFF);
    rtp[4] = static_cast<uint8_t>((rtpTimestamp >> 24) & 0xFF);
    rtp[5] = static_cast<uint8_t>((rtpTimestamp >> 16) & 0xFF);
    rtp[6] = static_cast<uint8_t>((rtpTimestamp >> 8) & 0xFF);
    rtp[7] = static_cast<uint8_t>(rtpTimestamp & 0xFF);
    rtp[8] = static_cast<uint8_t>((rtpSsrc_ >> 24) & 0xFF);
    rtp[9] = static_cast<uint8_t>((rtpSsrc_ >> 16) & 0xFF);
    rtp[10] = static_cast<uint8_t>((rtpSsrc_ >> 8) & 0xFF);
    rtp[11] = static_cast<uint8_t>(rtpSsrc_ & 0xFF);

    std::memcpy(rtp + 12, payload, payloadSize);

    uint16_t currentSeq = rtpSequenceNumber_;
    rtpSequenceNumber_++;

    {
        std::lock_guard<std::mutex> lock(retransmitMutex_);
        retransmitBuffer_.push_back({currentSeq, std::vector<uint8_t>(rtp, rtp + packetSize)});
        if (retransmitBuffer_.size() > kMaxRetransmitBufferSize) {
            retransmitBuffer_.pop_front();
        }
    }

    rtc::binary bin(reinterpret_cast<const std::byte*>(rtp), reinterpret_cast<const std::byte*>(rtp + packetSize));
    videoTrack_->send(std::move(bin));
}

bool WebRTCStreamer::SendVideoFrame(const uint8_t* data, size_t size, uint64_t captureTimestampUs) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !peerConnected_ || !videoTrack_ || !videoTrack_->isOpen() || !data || size == 0) {
        return false;
    }

    try {
        uint32_t rtpTimestamp = static_cast<uint32_t>((captureTimestampUs * 9) / 100);

        struct NalInfo {
            size_t payloadOffset{0};
            size_t payloadSize{0};
        };

        std::vector<NalInfo> nals;
        size_t i = 0;
        size_t prevNalPayloadStart = 0;
        bool inNal = false;

        while (i < size) {
            size_t startCodeLen = 0;
            if (i + 2 < size && data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    startCodeLen = 3;
                } else if (i + 3 < size && data[i + 2] == 0 && data[i + 3] == 1) {
                    startCodeLen = 4;
                }
            }

            if (startCodeLen > 0) {
                if (inNal) {
                    size_t nalPayloadEnd = i;
                    if (nalPayloadEnd > prevNalPayloadStart) {
                        nals.push_back({prevNalPayloadStart, nalPayloadEnd - prevNalPayloadStart});
                    }
                }
                prevNalPayloadStart = i + startCodeLen;
                inNal = true;
                i += startCodeLen;
                continue;
            }
            i++;
        }

        if (inNal && size > prevNalPayloadStart) {
            nals.push_back({prevNalPayloadStart, size - prevNalPayloadStart});
        }

        constexpr size_t kMaxRtpPayload = 1120;

        for (size_t nalIdx = 0; nalIdx < nals.size(); ++nalIdx) {
            const auto& nal = nals[nalIdx];
            if (nal.payloadSize == 0) continue;

            const uint8_t* nalData = data + nal.payloadOffset;
            size_t nalSize = nal.payloadSize;
            bool isLastNal = (nalIdx == nals.size() - 1);

            if (nalSize <= kMaxRtpPayload) {
                bool marker = isLastNal;
                SendRtpPacket(nalData, nalSize, marker, rtpTimestamp);
            } else {
                if (nalSize < 2) continue;
                uint8_t nalHeader0 = nalData[0];
                uint8_t nalHeader1 = nalData[1];
                uint8_t nalType = (nalHeader0 >> 1) & 0x3F;

                uint8_t payloadHdr0 = (nalHeader0 & 0x81) | (49 << 1);
                uint8_t payloadHdr1 = nalHeader1;

                const uint8_t* payloadData = nalData + 2;
                size_t payloadRemaining = nalSize - 2;
                bool isStart = true;

                while (payloadRemaining > 0) {
                    size_t chunkPayloadSize = (std::min)(kMaxRtpPayload - 3, payloadRemaining);
                    bool isEnd = (chunkPayloadSize == payloadRemaining);

                    uint8_t fuHeader = (isStart ? 0x80 : 0x00) | (isEnd ? 0x40 : 0x00) | nalType;

                    std::vector<uint8_t> fuPacket(3 + chunkPayloadSize);
                    fuPacket[0] = payloadHdr0;
                    fuPacket[1] = payloadHdr1;
                    fuPacket[2] = fuHeader;
                    std::memcpy(fuPacket.data() + 3, payloadData, chunkPayloadSize);

                    bool marker = isLastNal && isEnd;
                    SendRtpPacket(fuPacket.data(), fuPacket.size(), marker, rtpTimestamp);

                    payloadData += chunkPayloadSize;
                    payloadRemaining -= chunkPayloadSize;
                    isStart = false;
                }
            }
        }

        return true;
    } catch (const std::exception& e) {
        std::cerr << "[WebRTC Host WARNING] SendVideoFrame: " << e.what() << std::endl;
        return false;
    } catch (...) {
        return false;
    }
}

void WebRTCStreamer::RetransmitPackets(const NackMessage& nack) {
    if (!videoTrack_ || !videoTrack_->isOpen()) return;

    uint16_t count = (std::min)(nack.count, kMaxNackCount);
    for (uint16_t i = 0; i < count; ++i) {
        uint16_t targetSeq = static_cast<uint16_t>(nack.firstSeq + i);
        rtc::binary packet;
        {
            std::lock_guard lock(retransmitMutex_);
            for (const auto& stored : retransmitBuffer_) {
                if (stored.seq == targetSeq) {
                    packet.assign(
                        reinterpret_cast<const std::byte*>(stored.data.data()),
                        reinterpret_cast<const std::byte*>(stored.data.data() + stored.data.size())
                    );
                    break;
                }
            }
        }
        if (!packet.empty()) {
            videoTrack_->send(std::move(packet));
        }
    }
}

void WebRTCStreamer::SendAudioFrame(const uint8_t* data, size_t size) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !peerConnected_ || !audioChannel_ || !audioChannel_->isOpen() || !data || size == 0) return;

    try {
        rtc::binary frame(reinterpret_cast<const std::byte*>(data), reinterpret_cast<const std::byte*>(data + size));
        audioChannel_->send(std::move(frame));
    } catch (...) {}
}

void WebRTCStreamer::SendCursorShape(const CursorShapeMessage& shape, const uint8_t* data) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !peerConnected_ || !cursorChannel_ || !cursorChannel_->isOpen()) return;

    try {
        size_t totalSize = sizeof(CursorShapeMessage) + shape.dataSize;
        if (totalSize > 128 * 1024) return;

        rtc::binary payload(totalSize);
        std::memcpy(payload.data(), &shape, sizeof(CursorShapeMessage));
        if (data && shape.dataSize > 0) {
            std::memcpy(payload.data() + sizeof(CursorShapeMessage), data, shape.dataSize);
        }
        cursorChannel_->send(std::move(payload));
    } catch (...) {}
}

void WebRTCStreamer::SendCursorPosition(const CursorPositionMessage& pos) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !peerConnected_ || !cursorChannel_ || !cursorChannel_->isOpen()) return;

    try {
        rtc::binary payload(
            reinterpret_cast<const std::byte*>(&pos),
            reinterpret_cast<const std::byte*>(&pos) + sizeof(CursorPositionMessage)
        );
        cursorChannel_->send(std::move(payload));
    } catch (...) {}
}
