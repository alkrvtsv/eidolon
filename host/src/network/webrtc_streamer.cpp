#include "network/webrtc_streamer.h"
#include "rtc_send.h"
#include "connection_log.h"
#include "signaling_message.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <windows.h>

WebRTCStreamer::WebRTCStreamer() {
    rtpPacketBuffer_.resize(ProtocolLimits::RTP_HEADER_BYTES + ProtocolLimits::RTP_PAYLOAD_BYTES);
}

WebRTCStreamer::~WebRTCStreamer() noexcept {
    Shutdown();
}

bool WebRTCStreamer::Initialize() {
    sessionExecutor_.Start([this] { CloseSession(); }, [this] { CheckInputDeadline(); });
    return true;
}

void WebRTCStreamer::CreatePeerConnection(const std::string& sessionId) {
    CloseSession();
    rates_.BeginSession(VideoRateController::Clock::now());
    if (videoRatesCallback_) videoRatesCallback_(rates_.Target());
    ConnectionLog::Event("session_start");
    signalingSessionId_ = sessionId;
    auto session = std::make_shared<SessionGate>();

    rtc::Configuration config;
    config.enableIceTcp = false;

    pc_ = std::make_shared<rtc::PeerConnection>(config);
    session_.store(session);

    pc_->onLocalDescription(sessionExecutor_.Bind(session, [this](rtc::Description desc) {
        std::cout << "[WebRTC Host] Local Description (" << desc.typeString() << ") -> Signaling" << std::endl;
        if (signalingSend_) {
            ConnectionLog::Event("local_description");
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

    pc_->onIceStateChange(sessionExecutor_.Bind(session, [](rtc::PeerConnection::IceState state) {
        ConnectionLog::Event("ice_state", state);
    }));
    pc_->onStateChange(sessionExecutor_.Bind(session, [this](rtc::PeerConnection::State state) {
        ConnectionLog::Event("peer_state", state);
        std::cout << "[WebRTC Host] State: " << state << std::endl;
        SetPeerConnected(state == rtc::PeerConnection::State::Connected);
        if (peerConnected_ && controlCallback_) {
            controlCallback_(ControlCommandType::RequestIDR);
        }
        if (peerConnected_) wlan_.Start(*pc_);
        else wlan_.Stop();
    }));

    rtc::Description::Video media("video", rtc::Description::Direction::SendOnly);
    media.addH265Codec(96);
    media.addSSRC(rtpSsrc_, "video-stream");
    videoTrack_ = pc_->addTrack(media);
    videoTrack_->onOpen(sessionExecutor_.Bind(session, [] { ConnectionLog::Event("video_track_open"); }));

    SetupDataChannels(session);
}

void WebRTCStreamer::SetPeerConnected(bool connected) {
    std::lock_guard lock(inputMutex_);
    const bool wasConnected = peerConnected_.exchange(connected);
    if (wasConnected != connected && inputResetCallback_) {
        inputResetCallback_();
    }
}

void WebRTCStreamer::CheckInputDeadline() {
    std::lock_guard lock(inputMutex_);
    if (inputWatchdog_.Expire(InputWatchdog::Clock::now()) && peerConnected_ &&
        !inputStateClosed_ && inputResetCallback_) {
        inputResetCallback_();
        std::cerr << "[Host] Input heartbeat timed out, released controls\n";
    }
    // An intervening heartbeat may have moved the deadline forward.
    if (auto due = inputWatchdog_.Deadline()) sessionExecutor_.ScheduleEarlier(*due);
}

void WebRTCStreamer::OnNetworkFeedback(const NetworkFeedbackMessage& fb) {
    const uint64_t totalPackets = static_cast<uint64_t>(fb.receivedPackets) + fb.lostPackets;
    if (totalPackets == 0) return;

    float lossRate = static_cast<float>(fb.lostPackets) / static_cast<float>(totalPackets);
    auto now = std::chrono::steady_clock::now();

    feedback_.store({LatestFeedback().count + 1, lossRate * 100.0f}, std::memory_order_relaxed);
    if (rates_.OnFeedback(lossRate, now)) {
        const auto target = rates_.Target();
        if (videoRatesCallback_) videoRatesCallback_(target);
        std::cout << "[BWE] Loss " << lossRate * 100.0f << "%, target "
                  << target.bitrateBps / 1000 << " kbps, " << target.fps << " FPS\n";
    }
}

void WebRTCStreamer::SetupDataChannels(const std::shared_ptr<SessionGate>& session) {
    rtc::DataChannelInit motionInit;
    motionInit.reliability.unordered = true;
    motionInit.reliability.maxRetransmits = 0;
    inputMotionChannel_ = pc_->createDataChannel(InputProtocol::MOTION_CHANNEL, motionInit);
    inputStateChannel_ = pc_->createDataChannel(InputProtocol::STATE_CHANNEL);

    const auto receiveInput = [this, &session](InputProtocol::Stream stream) {
        return SessionGate::Guard(session, [this, stream](std::variant<rtc::binary, std::string> data) {
            if (const auto* bin = std::get_if<rtc::binary>(&data)) {
                HandleInputMessage(stream, {reinterpret_cast<const uint8_t*>(bin->data()), bin->size()});
            }
        });
    };
    inputMotionChannel_->onMessage(receiveInput(InputProtocol::Stream::Motion));
    inputStateChannel_->onMessage(receiveInput(InputProtocol::Stream::State));
    inputStateChannel_->onClosed(SessionGate::Guard(session, [this] {
        std::lock_guard lock(inputMutex_);
        inputStateClosed_ = true;
        if (peerConnected_ && inputResetCallback_) {
            inputResetCallback_();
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
    controlChannel_->onOpen(sessionExecutor_.Bind(session, [] { ConnectionLog::Event("control_open"); }));

    auto dispatchControl = sessionExecutor_.Bind(session, [this](const rtc::binary& bytes) {
        HandleControlMessage({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
    });
    controlChannel_->onMessage([dispatchControl = std::move(dispatchControl)](std::variant<rtc::binary, std::string> data) {
        if (auto* bin = std::get_if<rtc::binary>(&data); bin && !bin->empty() &&
            bin->size() <= PROTOCOL_MESSAGE_SIZE<ClientConfigMessage>) {
            dispatchControl(std::move(*bin));
        }
    });
}

void WebRTCStreamer::HandleInputMessage(InputProtocol::Stream stream, std::span<const uint8_t> bytes) {
    if (bytes.empty()) return;
    const auto type = static_cast<MessageType>(bytes.front());
    if (InputProtocol::StreamFor(type) != stream) return;

    std::lock_guard lock(inputMutex_);
    if (!peerConnected_ || inputStateClosed_ || !inputCallback_ ||
        !inputWatchdog_.AllowsInput(InputWatchdog::Clock::now())) return;
    if (type == MessageType::InputMouseAbsolute) {
        const auto message = ReadProtocolMessage<MouseAbsoluteMessage>(bytes);
        if (!message || (lastAbsoluteInputSequence_ &&
                         !InputProtocol::IsNewerSequence(message->sequence, *lastAbsoluteInputSequence_))) return;
        lastAbsoluteInputSequence_ = message->sequence;
    }
    inputCallback_(bytes.data(), bytes.size());
}

void WebRTCStreamer::HandleControlMessage(std::span<const uint8_t> bytes) {
    switch (static_cast<MessageType>(bytes.front())) {
    case MessageType::ControlCommand:
        if (const auto command = ReadProtocolMessage<ControlCommandMessage>(bytes);
            command && command->command == ControlCommandType::KeepAlive) {
            std::lock_guard lock(inputMutex_);
            if (!peerConnected_ || inputStateClosed_) break;
            const auto now = InputWatchdog::Clock::now();
            if (inputWatchdog_.Expire(now) && inputResetCallback_) inputResetCallback_();
            sessionExecutor_.ScheduleEarlier(inputWatchdog_.Heartbeat(now));
        } else if (command && command->command == ControlCommandType::RequestIDR && controlCallback_) {
            controlCallback_(command->command);
        }
        break;
    case MessageType::ClientConfig:
        if (const auto config = ReadProtocolMessage<ClientConfigMessage>(bytes);
            config && config->width > 0 && config->height > 0 && config->maxBitrateKbps <= ProtocolLimits::MAX_BITRATE_KBPS) {
            ConnectionLog::Event("client_config");
            rates_.Configure(*config, VideoRateController::Clock::now());
            const auto target = rates_.Target();
            if (videoRatesCallback_) videoRatesCallback_(target);
            std::cout << "[Host] ClientConfig " << config->width << "x" << config->height
                      << " @" << config->refreshRate << " Hz, max " << config->maxBitrateKbps
                      << " kbps, target " << target.bitrateBps / 1000 << " kbps, " << target.fps << " FPS\n";
        }
        break;
    case MessageType::NetworkFeedback:
        if (const auto feedback = ReadProtocolMessage<NetworkFeedbackMessage>(bytes)) {
            OnNetworkFeedback(*feedback);
        }
        break;
    case MessageType::NackRequest:
        if (const auto nack = ReadProtocolMessage<NackMessage>(bytes);
            nack && nack->count > 0 && nack->count <= ProtocolLimits::NACK_PACKETS) {
            RetransmitPackets(*nack);
        }
        break;
    default:
        break;
    }
}

void WebRTCStreamer::Shutdown() noexcept {
    sessionExecutor_.Stop();
}

void WebRTCStreamer::CloseSession() noexcept {
    SetPeerConnected(false);
    wlan_.Stop();
    if (auto session = session_.exchange(nullptr)) {
        session->Retire();
        ConnectionLog::Event("session_closed");
        loggedVideoAttempt_ = loggedVideoSubmission_ = false;
    }
    sessionExecutor_.CancelDeadline();
    inputWatchdog_ = {};
    inputStateClosed_ = false;
    lastAbsoluteInputSequence_.reset();
    hasRemoteDescription_ = false;
    signalingSessionId_.clear();
    pendingCandidates_.clear();
    retransmitBuffer_.clear();

    CloseSessionTransport(std::move(videoTrack_));
    CloseSessionTransport(std::move(inputMotionChannel_));
    CloseSessionTransport(std::move(inputStateChannel_));
    CloseSessionTransport(std::move(audioChannel_));
    CloseSessionTransport(std::move(cursorChannel_));
    CloseSessionTransport(std::move(controlChannel_));
    CloseSessionTransport(std::move(pc_));
}

void WebRTCStreamer::ProcessSignalingMessage(const std::string& msg) {
    sessionExecutor_.Bind([this](std::string message) { HandleSignalingMessage(message); })(msg);
}

void WebRTCStreamer::OnSignalingDisconnected() {
    sessionExecutor_.Bind([this] {
        CloseSession();
    })();
}

void WebRTCStreamer::HandleSignalingMessage(const std::string& msg) {
    try {
        const auto data = ParseSignalingMessage(msg);
        const auto* type = FindSignalingString(data, "type");
        if (!type) return;

        if (*type == "protocol_error") {
            ConnectionLog::Event("protocol_rejected");
            std::cerr << "[WebRTC Host] Signaling rejected the protocol version or stream profile" << std::endl;
            CloseSession();
            return;
        }
        if (!UsesSupportedProtocol(data)) {
            if (*type == "start_session") {
                std::cerr << "[WebRTC Host] Unsupported signaling protocol version" << std::endl;
            }
            return;
        }
        const auto* sessionId = FindSignalingSessionId(data);
        if (!sessionId) return;

        if (*type == "start_session") {
            if (!UsesSupportedProfile(data)) {
                std::cerr << "[WebRTC Host] Unsupported stream profile" << std::endl;
                return;
            }
            if (*sessionId == signalingSessionId_) return;
            std::cout << "[WebRTC Host] Starting negotiated session" << std::endl;
            try {
                CreatePeerConnection(*sessionId);
            } catch (...) {
                CloseSession();
                throw;
            }
        } else if (*sessionId != signalingSessionId_) {
            return;
        } else if (*type == "end_session") {
            CloseSession();
        } else if (*type == "answer" && pc_ && !hasRemoteDescription_) {
            ConnectionLog::Event("answer_received");
            const auto* sdp = FindSignalingString(data, "sdp");
            if (!sdp || sdp->empty()) return;
            rtc::Description answer(*sdp, *type);
            if (!answer.hasAudioOrVideo()) return;
            std::cout << "[WebRTC Host] Setting remote Answer" << std::endl;
            pc_->setRemoteDescription(std::move(answer));
            hasRemoteDescription_ = true;
            ConnectionLog::Event("answer_applied");
            ApplyPendingIceCandidates(*pc_, pendingCandidates_);
        } else if (*type == "ice_candidate" && pc_) {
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
        ConnectionLog::Event("signaling_error");
        std::cerr << "[WebRTC Host] Signaling Error: " << e.what() << std::endl;
    }
}

bool WebRTCStreamer::SendRtpPacket(const uint8_t* payload, size_t payloadSize, bool marker, uint32_t rtpTimestamp,
                                   VideoSubmission& submission) {
    if (!videoTrack_ || !videoTrack_->isOpen()) return false;

    size_t packetSize = ProtocolLimits::RTP_HEADER_BYTES + payloadSize;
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

    std::memcpy(rtp + ProtocolLimits::RTP_HEADER_BYTES, payload, payloadSize);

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
    if (submission.packetCount++ == 0) {
        submission.firstSequence = currentSeq;
        submission.firstSend = std::chrono::steady_clock::now();
    }
    return videoTrack_->send(std::move(bin));
}

WebRTCStreamer::VideoSubmission WebRTCStreamer::SendVideoFrame(const uint8_t* data, size_t size,
                                                               uint64_t captureTimestampUs) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !peerConnected_) return {};
    if (!loggedVideoAttempt_) {
        loggedVideoAttempt_ = true;
        ConnectionLog::Event("first_video_attempt", videoTrack_ && videoTrack_->isOpen() ? "open" : "not_open");
    }
    if (!videoTrack_ || !videoTrack_->isOpen() || !data || size == 0) {
        return {};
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
        if (nals.empty()) return {};

        constexpr uint8_t VPS = 32;
        constexpr uint8_t PPS = 34;
        constexpr uint8_t IDR_W_RADL = 19;
        constexpr uint8_t IDR_N_LP = 20;
        std::array<bool, PPS - VPS + 1> parameterSets{};
        bool sawVideoNal = false;
        bool recoveryPoint = false;
        bool allPacketsSent = true;
        VideoSubmission submission{};
        for (size_t nalIdx = 0; nalIdx < nals.size(); ++nalIdx) {
            const auto& nal = nals[nalIdx];
            if (nal.payloadSize < 2) return {};

            const uint8_t* nalData = data + nal.payloadOffset;
            const uint8_t nalType = (nalData[0] >> 1) & 0x3F;
            size_t nalSize = nal.payloadSize;
            bool isLastNal = (nalIdx == nals.size() - 1);
            if (nalType >= VPS && nalType <= PPS) {
                parameterSets[nalType - VPS] = true;
            } else if (nalType < VPS && !sawVideoNal) {
                sawVideoNal = true;
                recoveryPoint = (nalType == IDR_W_RADL || nalType == IDR_N_LP) &&
                    std::all_of(parameterSets.begin(), parameterSets.end(), [](bool present) { return present; });
            }

            if (nalSize <= ProtocolLimits::RTP_PAYLOAD_BYTES) {
                bool marker = isLastNal;
                allPacketsSent = SendRtpPacket(nalData, nalSize, marker, rtpTimestamp, submission) && allPacketsSent;
            } else {
                uint8_t nalHeader0 = nalData[0];
                uint8_t nalHeader1 = nalData[1];
                uint8_t payloadHdr0 = (nalHeader0 & 0x81) | (49 << 1);
                uint8_t payloadHdr1 = nalHeader1;

                const uint8_t* payloadData = nalData + 2;
                size_t payloadRemaining = nalSize - 2;
                bool isStart = true;

                while (payloadRemaining > 0) {
                    size_t chunkPayloadSize = (std::min)(ProtocolLimits::RTP_PAYLOAD_BYTES - 3, payloadRemaining);
                    bool isEnd = (chunkPayloadSize == payloadRemaining);

                    uint8_t fuHeader = (isStart ? 0x80 : 0x00) | (isEnd ? 0x40 : 0x00) | nalType;

                    std::vector<uint8_t> fuPacket(3 + chunkPayloadSize);
                    fuPacket[0] = payloadHdr0;
                    fuPacket[1] = payloadHdr1;
                    fuPacket[2] = fuHeader;
                    std::memcpy(fuPacket.data() + 3, payloadData, chunkPayloadSize);

                    bool marker = isLastNal && isEnd;
                    allPacketsSent = SendRtpPacket(fuPacket.data(), fuPacket.size(), marker, rtpTimestamp, submission) && allPacketsSent;

                    payloadData += chunkPayloadSize;
                    payloadRemaining -= chunkPayloadSize;
                    isStart = false;
                }
            }
        }

        submission.submitted = allPacketsSent;
        submission.recoveryPoint = allPacketsSent && recoveryPoint;
        submission.rtpTimestamp = rtpTimestamp;
        if (allPacketsSent && !loggedVideoSubmission_) {
            loggedVideoSubmission_ = true;
            ConnectionLog::Event("first_video_submitted", recoveryPoint ? "idr" : "delta");
        }
        return submission;
    } catch (const std::exception& e) {
        std::cerr << "[WebRTC Host WARNING] SendVideoFrame: " << e.what() << std::endl;
        return {};
    } catch (...) {
        return {};
    }
}

void WebRTCStreamer::RetransmitPackets(const NackMessage& nack) {
    if (!videoTrack_ || !videoTrack_->isOpen()) return;

    for (uint16_t i = 0; i < nack.count; ++i) {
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
        if (!packet.empty() && TrySendRtc(*videoTrack_, std::move(packet), "Retransmit video packet") != RtcSendResult::Sent) {
            return;
        }
    }
}

void WebRTCStreamer::SendAudioFrame(const uint8_t* data, size_t size) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !peerConnected_ || !audioChannel_ || !audioChannel_->isOpen() || !data || size == 0) return;

    try {
        rtc::binary frame(reinterpret_cast<const std::byte*>(data), reinterpret_cast<const std::byte*>(data + size));
        TrySendRtc(*audioChannel_, std::move(frame), "Send audio");
    } catch (const std::exception& error) {
        ReportRtcSendFailure("Allocate audio message", error);
    }
}

void WebRTCStreamer::SendCursorShape(const CursorShapeMessage& shape, const uint8_t* data) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !peerConnected_ || !cursorChannel_ || !cursorChannel_->isOpen()) return;

    try {
        if (!data || !IsValidCursorShape(shape, shape.dataSize)) return;
        const auto header = WriteProtocolMessage(shape);
        rtc::binary payload(header.size() + shape.dataSize);
        std::memcpy(payload.data(), header.data(), header.size());
        std::memcpy(payload.data() + header.size(), data, shape.dataSize);
        TrySendRtc(*cursorChannel_, std::move(payload), "Send cursor shape");
    } catch (const std::exception& error) {
        ReportRtcSendFailure("Allocate cursor shape message", error);
    }
}

void WebRTCStreamer::SendCursorPosition(const CursorPositionMessage& pos) {
    SessionGate::Operation operation(session_.load());
    if (!operation || !peerConnected_ || !cursorChannel_ || !cursorChannel_->isOpen()) return;

    try {
        const auto bytes = WriteProtocolMessage(pos);
        TrySendRtc(*cursorChannel_, rtc::binary(bytes.begin(), bytes.end()), "Send cursor position");
    } catch (const std::exception& error) {
        ReportRtcSendFailure("Allocate cursor position message", error);
    }
}
