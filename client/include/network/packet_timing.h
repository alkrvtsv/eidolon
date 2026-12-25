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
