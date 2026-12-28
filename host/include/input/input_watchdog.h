#pragma once

#include <chrono>
#include <optional>

// Guarded by the same mutex as input injection. Older clients without a
// heartbeat keep the existing disconnect and channel-close behavior.
class InputWatchdog {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;

    Time Heartbeat(Time now) {
        expired_ = false;
        deadline_ = now + std::chrono::seconds(1);
        return *deadline_;
    }

    bool Expire(Time now) {
        if (!deadline_ || now < *deadline_) return false;
        deadline_.reset();
        expired_ = true;
        return true;
    }

    bool AllowsInput(Time now) const {
        return !expired_ && (!deadline_ || now < *deadline_);
    }

    std::optional<Time> Deadline() const { return deadline_; }

private:
    std::optional<Time> deadline_;
    bool expired_{};
};
