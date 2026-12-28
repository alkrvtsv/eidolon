#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

class FramePacer {
    using Duration = std::chrono::microseconds;

public:
    static constexpr auto CaptureTimeout = std::chrono::milliseconds(2);

    // The encoder uses integer FPS. Always derive the period from its active rate.
    Duration Interval(uint32_t fps) const {
        return Period(fps) - (fps == previousFps_ ? lateness_ : Duration::zero());
    }

    void OnEncoded(uint32_t fps, Duration elapsed) {
        const auto late = elapsed - Interval(fps);
        previousFps_ = fps;
        // A DXGI timeout can cross the deadline. Carry at most one poll forward,
        // and discard the debt after a stall instead of sending a catch-up burst.
        lateness_ = late > Duration::zero() && late <= Period(fps) / 2
            ? (std::min)(late, Duration(CaptureTimeout)) : Duration::zero();
    }

private:
    static constexpr Duration Period(uint32_t fps) {
        return Duration(1'000'000u / fps);
    }

    uint32_t previousFps_{};
    Duration lateness_{};
};
