#pragma once

#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>

#pragma pack(push, 1)

enum class MessageType : uint8_t {
    InputMouseRelative = 1,
    InputMouseButton = 2,
    InputMouseWheel = 3,
    InputKeyboard = 4,
    CursorPosition = 5,
    CursorShape = 6,
    ControlCommand = 7,
    InputMouseAbsolute = 8,
    ClientConfig = 9,
    NetworkFeedback = 10,
    NackRequest = 11
};

struct MouseRelativeMessage {
    MessageType type{MessageType::InputMouseRelative};
    int32_t deltaX{0};
    int32_t deltaY{0};
};

struct MouseAbsoluteMessage {
    MessageType type{MessageType::InputMouseAbsolute};
    uint16_t x{0};
    uint16_t y{0};
};

struct MouseButtonMessage {
    MessageType type{MessageType::InputMouseButton};
    uint8_t button{0};
    uint8_t pressed{0};
};

struct MouseWheelMessage {
    MessageType type{MessageType::InputMouseWheel};
    int32_t deltaX{0};
    int32_t deltaY{0};
};

struct KeyboardMessage {
    MessageType type{MessageType::InputKeyboard};
    uint16_t vkCode{0};
    uint8_t pressed{0};
};

struct CursorPositionMessage {
    MessageType type{MessageType::CursorPosition};
    int32_t x{0};
    int32_t y{0};
    uint8_t visible{1};
};

struct CursorShapeMessage {
    MessageType type{MessageType::CursorShape};
    uint32_t width{0};
    uint32_t height{0};
    int32_t hotspotX{0};
    int32_t hotspotY{0};
    uint32_t dataSize{0};
};

enum class ControlCommandType : uint8_t {
    RequestIDR = 1,
    KeepAlive = 2
};

struct ControlCommandMessage {
    MessageType type{MessageType::ControlCommand};
    ControlCommandType command{ControlCommandType::RequestIDR};
};

struct ClientConfigMessage {
    MessageType type{MessageType::ClientConfig};
    uint32_t width{1920};
    uint32_t height{1080};
    uint32_t refreshRate{60};
    uint32_t maxBitrateKbps{35000};
};

struct NetworkFeedbackMessage {
    MessageType type{MessageType::NetworkFeedback};
    uint32_t receivedPackets{0};
    uint32_t lostPackets{0};
    uint32_t frameJitterMs{0};
};

struct NackMessage {
    MessageType type{MessageType::NackRequest};
    uint16_t firstSeq{0};
    uint16_t count{0};
};
#pragma pack(pop)

namespace ProtocolLimits {

inline constexpr std::size_t CURSOR_SIDE = 256;
inline constexpr std::size_t CURSOR_MESSAGE_BYTES = 128 * 1024;
inline constexpr std::size_t OPUS_PACKET_BYTES = 4000;
inline constexpr uint16_t NACK_PACKETS = 64;
inline constexpr std::size_t RTP_HEADER_BYTES = 12;
inline constexpr std::size_t RTP_PAYLOAD_BYTES = 1120;
inline constexpr std::size_t HEVC_START_CODE_BYTES = 4;
inline constexpr std::size_t RTP_SEQUENCE_WINDOW = (std::numeric_limits<int16_t>::max)();
inline constexpr std::size_t VIDEO_FRAME_BYTES =
    RTP_SEQUENCE_WINDOW * (RTP_PAYLOAD_BYTES + HEVC_START_CODE_BYTES);
inline constexpr uint32_t MAX_BITRATE_KBPS = (std::numeric_limits<uint32_t>::max)() / 1250;

}

template <typename Message>
std::optional<Message> ReadPackedMessage(std::span<const uint8_t> bytes) noexcept {
    static_assert(std::is_trivially_copyable_v<Message>);
    Message message{};
    if (bytes.size() != sizeof(Message) || bytes.front() != static_cast<uint8_t>(message.type)) {
        return std::nullopt;
    }
    std::memcpy(&message, bytes.data(), sizeof(Message));
    return message;
}

inline bool IsValidCursorShape(const CursorShapeMessage& shape, std::size_t payloadSize) noexcept {
    return shape.width > 0 && shape.width <= ProtocolLimits::CURSOR_SIDE &&
           shape.height > 0 && shape.height <= ProtocolLimits::CURSOR_SIDE &&
           payloadSize == shape.dataSize && payloadSize == shape.width * shape.height * 4 &&
           payloadSize <= ProtocolLimits::CURSOR_MESSAGE_BYTES - sizeof(CursorShapeMessage);
}
