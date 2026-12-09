#pragma once

#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

inline constexpr int SIGNALING_PROTOCOL_VERSION = 1;
inline constexpr std::string_view STREAM_PROFILE = "hevc-opus-input-v1";

inline nlohmann::json MakeSignalingRegistration(std::string_view role) {
    return {{"type", "register"}, {"role", role}, {"version", SIGNALING_PROTOCOL_VERSION}, {"profile", STREAM_PROFILE}};
}

inline nlohmann::json MakeSessionMessage(std::string_view type, const std::string& sessionId) {
    return {{"type", type}, {"version", SIGNALING_PROTOCOL_VERSION}, {"sessionId", sessionId}};
}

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

inline bool UsesSupportedProtocol(const nlohmann::json& message) {
    const auto version = message.find("version");
    return version != message.end() && version->is_number_integer() && *version == SIGNALING_PROTOCOL_VERSION;
}

inline bool UsesSupportedProfile(const nlohmann::json& message) {
    const auto* profile = FindSignalingString(message, "profile");
    return profile && *profile == STREAM_PROFILE;
}

inline const std::string* FindSignalingSessionId(const nlohmann::json& message) {
    const auto* id = FindSignalingString(message, "sessionId");
    if (!id || id->size() != 32 || !std::all_of(id->begin(), id->end(), [](char value) {
        return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
    })) {
        return nullptr;
    }
    return id;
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
