#pragma once

#include "protocol.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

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
        requestedFps_ = 0;
        evidenceSince_.reset();
        allowReductionAt_ = now;
        target_.bitrateBps = ceilingBps_ = VideoRates{}.bitrateBps;
        recovery_ = {};
        lastChange_ = now;
    }

    void Configure(const ClientConfigMessage& config, Clock::time_point now) {
        const auto fps = std::clamp(config.refreshRate ? config.refreshRate : 60u, 30u, 144u);
        // Repeated ClientConfig messages must not cancel an active reduction.
        if (fps != requestedFps_) {
            target_.fps = requestedFps_ = fps;
            evidenceSince_.reset();
            allowReductionAt_ = now;
        }
        if (!config.maxBitrateKbps || config.maxBitrateKbps > ProtocolLimits::MAX_BITRATE_KBPS) return;
        const auto limit = config.maxBitrateKbps * 1000u;
        if (limit == ceilingBps_) return;
        ceilingBps_ = limit;
        target_.bitrateBps = (std::min)(target_.bitrateBps, limit);
        recovery_ = {};
        lastChange_ = now;
    }

    bool OnFeedback(float lossRate, Clock::time_point now) {
        using namespace std::chrono_literals;
        if (now - lastReport_ > 500ms) {
            evidenceSince_.reset();
            recovery_.cleanSince.reset();
        }
        lastReport_ = now;
        auto next = target_.bitrateBps;
        if (lossRate > 0) {
            recovery_.cleanSince.reset();
            // Once a probe encounters loss the old target is no longer a useful guide.
            if (recovery_.rising) {
                recovery_ = {};
                recovery_.cautious = true;
            } else if (lossRate > HighLoss && !recovery_.peak && !recovery_.cautious) {
                recovery_.peak = next;
            }
        }
        if (lossRate > HighLoss) {
            // After lifting a low cap, loss must never push the target back up.
            const auto floor = (std::min)(BitrateFloor, next);
            next = (std::max)(floor, static_cast<uint32_t>(next * 0.85f));
        } else if (lossRate == 0.0f) {
            if (!recovery_.cleanSince) recovery_.cleanSince = now;
            const auto clean = now - *recovery_.cleanSince;
            if (clean >= 5s) recovery_.cautious = false;
            if (now - lastChange_ >= 500ms && next < ceilingBps_) {
                uint32_t step = 1'000'000;
                if (next < recovery_.peak && clean >= 1s) {
                    // Bound the probe by both the current rate and the remaining gap.
                    const auto probe = (std::min)(next / 10, (recovery_.peak - next) / 2);
                    step = std::clamp(probe, step, 3'000'000u);
                }
                next = (std::min)(next + step, ceilingBps_);
                recovery_.rising = next < recovery_.peak;
                if (!recovery_.rising) recovery_.peak = 0;
            }
        }
        const bool bitrateChanged = next != target_.bitrateBps;
        if (bitrateChanged) {
            target_.bitrateBps = next;
            lastChange_ = now;
        }
        const bool fpsChanged = UpdateFps(lossRate, now);
        return bitrateChanged || fpsChanged;
    }

private:
    static constexpr uint32_t BitrateFloor = 8'000'000;
    static constexpr float HighLoss = 0.05f;

    bool UpdateFps(float lossRate, Clock::time_point now) {
        using namespace std::chrono_literals;
        if (requestedFps_ <= 60) return false;
        const bool reduced = target_.fps < requestedFps_;
        const bool qualifying = reduced ? lossRate <= 0.01f : lossRate > HighLoss;
        if (!qualifying) {
            evidenceSince_.reset();
            return false;
        }
        if (!evidenceSince_) evidenceSince_ = now;
        const auto duration = now - *evidenceSince_;
        if (reduced) {
            if (duration < 3s) return false;
            target_.fps = requestedFps_;
            allowReductionAt_ = now + 5s;
        } else {
            if (duration < 1s || now < allowReductionAt_ || target_.bitrateBps > BitrateFloor) return false;
            target_.fps = (std::max)(60u, requestedFps_ / 2);
        }
        evidenceSince_.reset();
        return true;
    }

    struct BitrateRecovery {
        uint32_t peak{};
        bool rising{};
        bool cautious{};
        std::optional<Clock::time_point> cleanSince;
    } recovery_;
    VideoRates target_{};
    uint32_t requestedFps_{};
    std::optional<Clock::time_point> evidenceSince_;
    Clock::time_point lastReport_{};
    Clock::time_point allowReductionAt_{};
    uint32_t ceilingBps_{VideoRates{}.bitrateBps};
    Clock::time_point lastChange_{};
};
