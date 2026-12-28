#pragma once

#include "session_execution.h"
#include <rtc/rtc.hpp>
#include <string>
#include <memory>
#include <functional>

class SignalingClient {
public:
    SignalingClient(std::string url, std::string role);
    ~SignalingClient() noexcept;

    void Connect();
    void Disconnect() noexcept;
    void SendText(const std::string& message);

    void SetOnMessageCallback(std::function<void(const std::string&)> callback) {
        onMessageReceived_ = std::move(callback);
    }

    void SetOnDisconnectCallback(std::function<void()> callback) {
        onDisconnect_ = std::move(callback);
    }

private:
    void Open();
    void Close(bool retry);

    std::string serverUrl_;
    std::string role_;
    SessionExecutor executor_;
    bool started_{false};
    // Everything below runs on the executor. A transport can emit both error and close.
    std::shared_ptr<rtc::WebSocket> ws_;
    bool firstAttempt_{true};
    uint64_t generation_{};
    bool registered_{false};
    bool sessionStarted_{false};
    std::chrono::steady_clock::time_point fastRetryUntil_{};
    std::chrono::milliseconds delay_{500};
    std::function<void(const std::string&)> onMessageReceived_;
    std::function<void()> onDisconnect_;
};
