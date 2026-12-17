#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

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

namespace InputProtocol {

inline constexpr char MOTION_CHANNEL[] = "input-motion-v2";
inline constexpr char STATE_CHANNEL[] = "input-state-v2";

enum class Stream { Motion, State };

constexpr std::optional<Stream> StreamFor(MessageType type) noexcept {
    switch (type) {
    case MessageType::InputMouseRelative:
    case MessageType::InputMouseAbsolute:
        return Stream::Motion;
    case MessageType::InputMouseButton:
    case MessageType::InputMouseWheel:
    case MessageType::InputKeyboard:
        return Stream::State;
    default:
        return std::nullopt;
    }
}

constexpr bool IsNewerSequence(uint32_t sequence, uint32_t previous) noexcept {
    const uint32_t distance = sequence - previous;
    return distance != 0 && distance < (uint32_t{1} << 31);
}

}

struct MouseRelativeMessage {
    MessageType type{MessageType::InputMouseRelative};
    int32_t deltaX{0};
    int32_t deltaY{0};
    static constexpr auto WIRE_FIELDS = std::tuple(&MouseRelativeMessage::type, &MouseRelativeMessage::deltaX,
                                                   &MouseRelativeMessage::deltaY);
};

struct MouseAbsoluteMessage {
    MessageType type{MessageType::InputMouseAbsolute};
    uint16_t x{0};
    uint16_t y{0};
    uint32_t sequence{0};
    static constexpr auto WIRE_FIELDS = std::tuple(&MouseAbsoluteMessage::type, &MouseAbsoluteMessage::x,
                                                   &MouseAbsoluteMessage::y, &MouseAbsoluteMessage::sequence);
};

struct MouseButtonMessage {
    MessageType type{MessageType::InputMouseButton};
    uint8_t button{0};
    uint8_t pressed{0};
    static constexpr auto WIRE_FIELDS = std::tuple(&MouseButtonMessage::type, &MouseButtonMessage::button,
                                                   &MouseButtonMessage::pressed);
};

struct MouseWheelMessage {
    MessageType type{MessageType::InputMouseWheel};
    int32_t deltaX{0};
    int32_t deltaY{0};
    static constexpr auto WIRE_FIELDS = std::tuple(&MouseWheelMessage::type, &MouseWheelMessage::deltaX,
                                                   &MouseWheelMessage::deltaY);
};

struct KeyboardMessage {
    MessageType type{MessageType::InputKeyboard};
    uint16_t vkCode{0};
    uint8_t pressed{0};
    static constexpr auto WIRE_FIELDS = std::tuple(&KeyboardMessage::type, &KeyboardMessage::vkCode,
                                                   &KeyboardMessage::pressed);
};

struct CursorPositionMessage {
    MessageType type{MessageType::CursorPosition};
    int32_t x{0};
    int32_t y{0};
    uint8_t visible{1};
    static constexpr auto WIRE_FIELDS = std::tuple(&CursorPositionMessage::type, &CursorPositionMessage::x,
                                                   &CursorPositionMessage::y, &CursorPositionMessage::visible);
};

struct CursorShapeMessage {
    MessageType type{MessageType::CursorShape};
    uint32_t width{0};
    uint32_t height{0};
    int32_t hotspotX{0};
    int32_t hotspotY{0};
    uint32_t dataSize{0};
    static constexpr auto WIRE_FIELDS = std::tuple(&CursorShapeMessage::type, &CursorShapeMessage::width,
                                                   &CursorShapeMessage::height, &CursorShapeMessage::hotspotX,
                                                   &CursorShapeMessage::hotspotY, &CursorShapeMessage::dataSize);
};

enum class ControlCommandType : uint8_t {
    RequestIDR = 1,
    KeepAlive = 2
};

struct ControlCommandMessage {
    MessageType type{MessageType::ControlCommand};
    ControlCommandType command{ControlCommandType::RequestIDR};
    static constexpr auto WIRE_FIELDS = std::tuple(&ControlCommandMessage::type, &ControlCommandMessage::command);
};

struct ClientConfigMessage {
    MessageType type{MessageType::ClientConfig};
    uint32_t width{1920};
    uint32_t height{1080};
    uint32_t refreshRate{60};
    uint32_t maxBitrateKbps{35000};
    static constexpr auto WIRE_FIELDS = std::tuple(&ClientConfigMessage::type, &ClientConfigMessage::width,
                                                   &ClientConfigMessage::height, &ClientConfigMessage::refreshRate,
                                                   &ClientConfigMessage::maxBitrateKbps);
};

struct NetworkFeedbackMessage {
    MessageType type{MessageType::NetworkFeedback};
    uint32_t receivedPackets{0};
    uint32_t lostPackets{0};
    uint32_t frameJitterMs{0};
    static constexpr auto WIRE_FIELDS = std::tuple(&NetworkFeedbackMessage::type, &NetworkFeedbackMessage::receivedPackets,
                                                   &NetworkFeedbackMessage::lostPackets, &NetworkFeedbackMessage::frameJitterMs);
};

struct NackMessage {
    MessageType type{MessageType::NackRequest};
    uint16_t firstSeq{0};
    uint16_t count{0};
    static constexpr auto WIRE_FIELDS = std::tuple(&NackMessage::type, &NackMessage::firstSeq, &NackMessage::count);
};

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

namespace ProtocolDetail {

template <typename Field>
constexpr void WriteField(std::byte*& output, Field value) noexcept {
    if constexpr (std::is_enum_v<Field>) {
        WriteField(output, static_cast<std::underlying_type_t<Field>>(value));
    } else {
        const uint64_t bits = std::bit_cast<std::make_unsigned_t<Field>>(value);
        for (std::size_t offset = 0; offset < sizeof(Field); ++offset) {
            *output++ = static_cast<std::byte>((bits >> (offset * 8)) & 0xFF);
        }
    }
}

template <typename Field>
constexpr void ReadField(const uint8_t*& input, Field& value) noexcept {
    if constexpr (std::is_enum_v<Field>) {
        std::underlying_type_t<Field> underlying{};
        ReadField(input, underlying);
        value = static_cast<Field>(underlying);
    } else {
        uint64_t bits = 0;
        for (std::size_t offset = 0; offset < sizeof(Field); ++offset) {
            bits |= static_cast<uint64_t>(*input++) << (offset * 8);
        }
        value = std::bit_cast<Field>(static_cast<std::make_unsigned_t<Field>>(bits));
    }
}

}

template <typename Message>
inline constexpr std::size_t PROTOCOL_MESSAGE_SIZE = std::apply([](auto... field) {
    return (sizeof(std::declval<Message>().*field) + ...);
}, Message::WIRE_FIELDS);

template <typename Message>
constexpr auto WriteProtocolMessage(const Message& message) noexcept {
    std::array<std::byte, PROTOCOL_MESSAGE_SIZE<Message>> bytes{};
    auto* output = bytes.data();
    std::apply([&](auto... field) {
        (ProtocolDetail::WriteField(output, message.*field), ...);
    }, Message::WIRE_FIELDS);
    return bytes;
}

template <typename Message>
constexpr std::optional<Message> ReadProtocolMessage(std::span<const uint8_t> bytes) noexcept {
    Message message{};
    if (bytes.size() != PROTOCOL_MESSAGE_SIZE<Message> || bytes.front() != static_cast<uint8_t>(message.type)) {
        return std::nullopt;
    }
    const auto* input = bytes.data();
    std::apply([&](auto... field) {
        (ProtocolDetail::ReadField(input, message.*field), ...);
    }, Message::WIRE_FIELDS);
    return message;
}

inline bool IsValidCursorShape(const CursorShapeMessage& shape, std::size_t payloadSize) noexcept {
    return shape.width > 0 && shape.width <= ProtocolLimits::CURSOR_SIDE &&
           shape.height > 0 && shape.height <= ProtocolLimits::CURSOR_SIDE &&
           payloadSize == shape.dataSize && payloadSize == shape.width * shape.height * 4 &&
           payloadSize <= ProtocolLimits::CURSOR_MESSAGE_BYTES - PROTOCOL_MESSAGE_SIZE<CursorShapeMessage>;
}
