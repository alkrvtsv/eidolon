#pragma once

#include <chrono>
#include <string>
#include <thread>

class WlanTrace {
public:
    using Clock = std::chrono::steady_clock;
    void Start(const std::string& performancePath, Clock::time_point origin) noexcept;
    void Stop() noexcept;

private:
    std::jthread worker_;
};
