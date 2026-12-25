#pragma once

#include <chrono>
#include <cstddef>

// Allow a burst of 14 frames plus two already pending, without waiting to fill the queue.
inline constexpr size_t VIDEO_QUEUE_NORMAL_DEPTH = 12;
inline constexpr size_t VIDEO_QUEUE_DEPTH_LIMIT = VIDEO_QUEUE_NORMAL_DEPTH + 4;
inline constexpr size_t VIDEO_QUEUE_CATCH_UP_DEPTH = 2;
inline constexpr auto VIDEO_CATCH_UP_BUDGET = std::chrono::milliseconds(8);
inline constexpr auto VIDEO_QUEUE_AGE_LIMIT = std::chrono::milliseconds(50);

struct VideoCatchUp {
    size_t skipped = 0;
    std::chrono::steady_clock::time_point deadline{};

    bool ShouldSkipPresent(size_t pending, std::chrono::steady_clock::time_point now) {
        if (pending == 0) return false;
        if (skipped == 0) {
            if (pending < VIDEO_QUEUE_CATCH_UP_DEPTH) return false;
            deadline = now + VIDEO_CATCH_UP_BUDGET;
        }
        if (now >= deadline || skipped >= VIDEO_QUEUE_DEPTH_LIMIT - 1) return false;
        ++skipped;
        return true;
    }
};
