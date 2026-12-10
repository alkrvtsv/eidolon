#pragma once

#include <chrono>
#include <exception>
#include <iostream>
#include <utility>

enum class RtcSendResult {
    Sent,
    NotImmediate,
    Failed
};

inline void ReportRtcSendFailure(const char* operation, const std::exception& error) {
    static thread_local auto lastReport = std::chrono::steady_clock::time_point::min();
    const auto now = std::chrono::steady_clock::now();
    if (lastReport == std::chrono::steady_clock::time_point::min() || now - lastReport >= std::chrono::seconds(1)) {
        std::cerr << "[WebRTC] " << operation << " failed: " << error.what() << '\n';
        lastReport = now;
    }
}

template <typename Sender, typename Payload>
RtcSendResult TrySendRtc(Sender& sender, Payload&& payload, const char* operation) {
    try {
        return sender.send(std::forward<Payload>(payload)) ? RtcSendResult::Sent : RtcSendResult::NotImmediate;
    } catch (const std::exception& error) {
        ReportRtcSendFailure(operation, error);
        return RtcSendResult::Failed;
    }
}
