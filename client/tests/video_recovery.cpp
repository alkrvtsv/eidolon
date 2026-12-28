#include "decoder/video_queue_policy.h"
#include "network/webrtc_client.h"
#include "spsc_queue.h"

// Exercise the receiver up to the decoder queue without a peer, GPU or session thread.
struct VideoRecoveryTest {
    using State = WebRTCClient::VideoInputState;
    using Result = WebRTCClient::VideoSubmission;
    WebRTCClient client;
    uint16_t sequence = 0;
    uint8_t timestamp = 1;

    void Send(std::initializer_list<uint8_t> payload, bool marker = true) {
        std::vector<uint8_t> packet(ProtocolLimits::RTP_HEADER_BYTES);
        packet[0] = 0x80;
        packet[1] = marker ? 0xE0 : 0x60;
        packet[2] = static_cast<uint8_t>(sequence >> 8);
        packet[3] = static_cast<uint8_t>(sequence);
        packet[7] = timestamp;
        packet.insert(packet.end(), payload);
        PacketTiming timing{PacketTiming::Clock::now(), sequence++};
        client.OnRtpPacketReceived(packet.data(), packet.size(), timing);
        if (marker) ++timestamp;
    }

    void SendIdr() {
        // Minimal parser fixtures: VPS/SPS/PPS id 0, 16x16, first IDR slice.
        // These headers are not intended for playback.
        Send({0x40, 1, 0x08}, false);
        Send({0x42, 1, 1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 0xa0, 0x88, 0x45}, false);
        Send({0x44, 1, 0xc0}, false);
        Send({0x26, 1, 0xa0, 0x80});
    }

    int Run() {
        struct Frame { unsigned generation; bool key; };
        SPSCQueue<Frame, VIDEO_QUEUE_DEPTH_LIMIT> queue;
        unsigned resets = 0;
        unsigned submissions = 0;
        client.SetDecoderResetCallback([&] { ++resets; });
        client.SetVideoCallback([&](auto, uint32_t rtpTimestamp, const auto&, bool starts) {
            if (rtpTimestamp != timestamp) return Result::Rejected;
            ++submissions;
            return queue.Push(Frame{resets, starts}) ? Result::Queued : Result::QueueFull;
        });
        client.BeginVideoRecovery(PacketTiming::Clock::now());
        SendIdr();
        if (client.videoInputState_ != State::Decoding || client.idrRequest_.waiting ||
            client.videoSize_ != Hevc::PictureSize{16, 16}) return 1;
        auto delta = [&] { Send({2, 1, 0x80}); };
        for (size_t i = 1; i < VIDEO_QUEUE_DEPTH_LIMIT; ++i) delta();
        if (resets || queue.Size() != VIDEO_QUEUE_DEPTH_LIMIT) return 2;
        delta();
        if (resets != 1 || !client.idrRequest_.waiting || client.videoInputState_ != State::WaitingForIDR) return 3;
        const auto before = submissions;
        SendIdr(); // Still full. Do not acknowledge recovery or reset twice.
        if (submissions != before + 1 || resets != 1 || !client.idrRequest_.waiting) return 4;
        Frame frame{};
        for (size_t i = 0; i < VIDEO_QUEUE_DEPTH_LIMIT; ++i) {
            if (!queue.Pop(frame) || frame.generation != 0 || frame.key != (i == 0)) return 5;
        }
        delta();
        Send({0x26, 1, 0xa0}); // Truncated IDR.
        if (submissions != before + 1 || !queue.Empty() || !client.idrRequest_.waiting) return 6;
        SendIdr();
        if (!queue.Pop(frame) || !frame.key || frame.generation != 1 ||
            client.idrRequest_.waiting || client.videoInputState_ != State::Decoding) return 7;
        delta();
        if (!queue.Pop(frame) || frame.key || frame.generation != 1 || !queue.Empty()) return 8;
        return 0;
    }
};

int main() {
    return VideoRecoveryTest{}.Run();
}
