#include "protocol.h"

template <typename Message, std::size_t Size>
constexpr bool MatchesFormat(const Message& message, const std::array<uint8_t, Size>& expected) {
    const auto encoded = WriteProtocolMessage(message);
    if (encoded.size() != expected.size()) {
        return false;
    }

    for (std::size_t index = 0; index < expected.size(); ++index) {
        if (std::to_integer<uint8_t>(encoded[index]) != expected[index]) {
            return false;
        }
    }

    const auto decoded = ReadProtocolMessage<Message>(expected);
    auto incorrectType = expected;
    incorrectType.front() = 0;
    return decoded && WriteProtocolMessage(*decoded) == encoded &&
           !ReadProtocolMessage<Message>(std::span(expected).first(Size - 1)) &&
           !ReadProtocolMessage<Message>(incorrectType);
}

static_assert(MatchesFormat(MouseRelativeMessage{MessageType::InputMouseRelative, -2, 0x12345678},
                            std::array<uint8_t, 9>{1, 0xFE, 0xFF, 0xFF, 0xFF, 0x78, 0x56, 0x34, 0x12}));
static_assert(MatchesFormat(MouseButtonMessage{MessageType::InputMouseButton, 5, 1},
                            std::array<uint8_t, 3>{2, 5, 1}));
static_assert(MatchesFormat(MouseWheelMessage{MessageType::InputMouseWheel, -1, 2},
                            std::array<uint8_t, 9>{3, 0xFF, 0xFF, 0xFF, 0xFF, 2, 0, 0, 0}));
static_assert(MatchesFormat(KeyboardMessage{MessageType::InputKeyboard, 0x1234, 1},
                            std::array<uint8_t, 4>{4, 0x34, 0x12, 1}));
static_assert(MatchesFormat(CursorPositionMessage{MessageType::CursorPosition, 1, -2, 0},
                            std::array<uint8_t, 10>{5, 1, 0, 0, 0, 0xFE, 0xFF, 0xFF, 0xFF, 0}));
static_assert(MatchesFormat(CursorShapeMessage{MessageType::CursorShape, 2, 3, 1, 0, 24},
                            std::array<uint8_t, 21>{6, 2, 0, 0, 0, 3, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 24, 0, 0, 0}));
static_assert(MatchesFormat(ControlCommandMessage{MessageType::ControlCommand, ControlCommandType::RequestIDR},
                            std::array<uint8_t, 2>{7, 1}));
static_assert(MatchesFormat(MouseAbsoluteMessage{MessageType::InputMouseAbsolute, 0x1234, 0xFFFF, 0x87654321},
                            std::array<uint8_t, 9>{8, 0x34, 0x12, 0xFF, 0xFF, 0x21, 0x43, 0x65, 0x87}));
static_assert(InputProtocol::StreamFor(MessageType::InputKeyboard) == InputProtocol::Stream::State);
static_assert(InputProtocol::StreamFor(MessageType::InputMouseButton) == InputProtocol::Stream::State);
static_assert(InputProtocol::StreamFor(MessageType::InputMouseWheel) == InputProtocol::Stream::State);
static_assert(InputProtocol::StreamFor(MessageType::InputMouseAbsolute) == InputProtocol::Stream::Motion);
static_assert(InputProtocol::StreamFor(MessageType::InputMouseRelative) == InputProtocol::Stream::Motion);
static_assert(!InputProtocol::StreamFor(MessageType::ControlCommand));
static_assert(InputProtocol::IsNewerSequence(8, 7));
static_assert(!InputProtocol::IsNewerSequence(8, 8));
static_assert(!InputProtocol::IsNewerSequence(7, 8));
static_assert(InputProtocol::IsNewerSequence(0, 0xFFFFFFFF));
static_assert(!InputProtocol::IsNewerSequence(0xFFFFFFFF, 0));
static_assert(!InputProtocol::IsNewerSequence(0x80000000, 0));
static_assert(MatchesFormat(ClientConfigMessage{MessageType::ClientConfig, 1920, 1080, 60, 35000},
                            std::array<uint8_t, 17>{9, 0x80, 7, 0, 0, 0x38, 4, 0, 0, 60, 0, 0, 0, 0xB8, 0x88, 0, 0}));
static_assert(MatchesFormat(NetworkFeedbackMessage{MessageType::NetworkFeedback, 0xFFFFFFFF, 1, 2},
                            std::array<uint8_t, 13>{10, 0xFF, 0xFF, 0xFF, 0xFF, 1, 0, 0, 0, 2, 0, 0, 0}));
static_assert(MatchesFormat(NackMessage{MessageType::NackRequest, 0xFFFF, 64},
                            std::array<uint8_t, 5>{11, 0xFF, 0xFF, 64, 0}));
