#pragma once

#include <chrono>
#include <cstdint>

struct PacketTiming {
    using Clock = std::chrono::steady_clock;
    Clock::time_point arrival{};
    uint16_t sequence{};
    int previousSequence{-1};
    double previousCallbackMs{-1};
    double idleMs{-1};
    double feedbackMs{-1};

    constexpr void IncludePrevious(const PacketTiming& previous, Clock::time_point end) {
        if (previous.arrival > end || end > arrival) return;
        using Ms = std::chrono::duration<double, std::milli>;
        previousSequence = previous.sequence;
        previousCallbackMs = Ms(end - previous.arrival).count();
        idleMs = Ms(arrival - end).count();
    }
};

// RTP uses a 90 kHz capture clock. Compare intervals, never absolute clocks.
struct FrameCadence {
    struct Sample {
        float intervalMs{};
        float jitterMs{};
    };

    static constexpr double HostIntervalMs(uint32_t current, uint32_t previous) {
        const uint32_t ticks = current - previous;
        return ticks < 0x80000000u ? ticks / 90.0 : 0.0;
    }

    constexpr Sample Observe(PacketTiming::Clock::time_point arrival, uint32_t timestamp, uint64_t generation) {
        Sample sample;
        if (havePrevious_ && generation == generation_) {
            const double interval = std::chrono::duration<double, std::milli>(arrival - arrival_).count();
            sample.intervalMs = static_cast<float>(interval);
            const double host = HostIntervalMs(timestamp, timestamp_);
            if (host > 0) {
                sample.jitterMs = static_cast<float>(interval > host ? interval - host : host - interval);
            }
        }
        arrival_ = arrival;
        timestamp_ = timestamp;
        generation_ = generation;
        havePrevious_ = true;
        return sample;
    }

private:
    PacketTiming::Clock::time_point arrival_{};
    uint32_t timestamp_{};
    uint64_t generation_{};
    bool havePrevious_{};
};
