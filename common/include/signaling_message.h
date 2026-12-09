#pragma once

#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

inline nlohmann::json ParseSignalingMessage(const std::string& message) {
    using ParseEvent = nlohmann::json::parse_event_t;
    try {
        return nlohmann::json::parse(message, [](int depth, ParseEvent event, nlohmann::json&) {
            if (event == ParseEvent::array_start || (event == ParseEvent::object_start && depth != 0)) {
                throw std::invalid_argument("Signaling expects a flat JSON object");
            }
            return true;
        }, false);
    } catch (const std::invalid_argument&) {
        return {};
    }
}

inline const std::string* FindSignalingString(const nlohmann::json& message, const char* field) {
    const auto value = message.find(field);
    if (value == message.end()) {
        return nullptr;
    }
    return value->get_ptr<const std::string*>();
}

inline void ApplyPendingIceCandidates(rtc::PeerConnection& connection, std::vector<rtc::Candidate>& pending) {
    auto candidates = std::exchange(pending, {});
    std::size_t rejected = 0;
    for (auto& candidate : candidates) {
        try {
            connection.addRemoteCandidate(std::move(candidate));
        } catch (const std::exception&) {
            ++rejected;
        }
    }
    if (rejected > 0) {
        std::cerr << "[WebRTC] Rejected " << rejected << " pending ICE candidate(s)\n";
    }
}
