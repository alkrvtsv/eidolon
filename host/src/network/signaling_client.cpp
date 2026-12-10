#include "network/signaling_client.h"
#include "rtc_send.h"
#include "signaling_message.h"

SignalingClient::SignalingClient(std::string url) : serverUrl_(std::move(url)) {
    ws_ = std::make_shared<rtc::WebSocket>();
}

SignalingClient::~SignalingClient() noexcept {
    Disconnect();
}

void SignalingClient::Connect() {
    if (callbacks_.load()) return;

    auto callbacks = std::make_shared<SessionGate>();
    callbacks_.store(callbacks);
    ws_->onOpen(SessionGate::Guard(callbacks, [this]() {
        const auto result = TrySendRtc(*ws_, MakeSignalingRegistration("host").dump(), "Register Host");
        if (onStateChange_) {
            onStateChange_(result != RtcSendResult::Failed);
        }
    }));

    ws_->onMessage(SessionGate::Guard(callbacks, [this](std::variant<rtc::binary, std::string> data) {
        const auto* message = std::get_if<std::string>(&data);
        if (message && !message->empty() && message->size() <= ws_->maxMessageSize() && onMessageReceived_) {
            onMessageReceived_(*message);
        }
    }));

    ws_->onClosed(SessionGate::Guard(callbacks, [this]() {
        if (onStateChange_) {
            onStateChange_(false);
        }
    }));

    ws_->onError(SessionGate::Guard(callbacks, [this](const std::string&) {
        if (onStateChange_) {
            onStateChange_(false);
        }
    }));

    ws_->open(serverUrl_);
}

void SignalingClient::Disconnect() noexcept {
    if (auto callbacks = callbacks_.exchange(nullptr)) {
        callbacks->Retire();
        ws_->resetCallbacks();
        ws_->close();
    }
}

void SignalingClient::SendText(const std::string& message) {
    SessionGate::Operation operation(callbacks_.load());
    if (operation && ws_->isOpen()) {
        if (TrySendRtc(*ws_, message, "Send Host signaling message") == RtcSendResult::Failed && onStateChange_) {
            onStateChange_(false);
        }
    }
}
