#pragma once

#include "protocol.h"
#include <algorithm>
#include <chrono>
#include <cstdint>

struct VideoRates {
    uint32_t fps{60};
    uint32_t bitrateBps{ClientConfigMessage{}.maxBitrateKbps * 1000u};
};

// Owned by the session executor. Publish the entire snapshot to the encoding loop.
class VideoRateController {
public:
    using Clock = std::chrono::steady_clock;

    VideoRates Target() const { return target_; }

    void BeginSession(Clock::time_point now) {
        // Keep the pipeline's FPS until the new peer supplies its refresh rate.
        // Otherwise reconnecting at the same FPS would restart NVENC twice.
        target_.bitrateBps = ceilingBps_ = VideoRates{}.bitrateBps;
        lastChange_ = now;
    }

    void Configure(const ClientConfigMessage& config, Clock::time_point now) {
        target_.fps = std::clamp(config.refreshRate ? config.refreshRate : 60u, 30u, 144u);
        if (!config.maxBitrateKbps || config.maxBitrateKbps > ProtocolLimits::MAX_BITRATE_KBPS) return;
        const auto limit = config.maxBitrateKbps * 1000u;
        if (limit == ceilingBps_) return;
        ceilingBps_ = limit;
        target_.bitrateBps = (std::min)(target_.bitrateBps, limit);
        lastChange_ = now;
    }

    bool OnFeedback(float lossRate, Clock::time_point now) {
        auto next = target_.bitrateBps;
        if (lossRate > 0.05f) {
            // After lifting a low cap, loss must never push the target back up.
            const auto floor = (std::min)(8'000'000u, next);
            next = (std::max)(floor, static_cast<uint32_t>(next * 0.85f));
        } else if (lossRate == 0.0f && now - lastChange_ >= std::chrono::milliseconds(500)) {
            next = (std::min)(next + 1'000'000u, ceilingBps_);
        }
        if (next == target_.bitrateBps) return false;
        target_.bitrateBps = next;
        lastChange_ = now;
        return true;
    }

private:
    VideoRates target_{};
    uint32_t ceilingBps_{VideoRates{}.bitrateBps};
    Clock::time_point lastChange_{};
};
