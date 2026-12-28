#pragma once

#include <chrono>
#include <fstream>
#include <mutex>
#include <string>

// Opt in before starting session threads. No addresses, payloads or exception text.
namespace ConnectionLog {
inline std::mutex mutex;
inline std::ofstream output;
inline unsigned remaining{};

inline auto Timestamp() noexcept {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

inline bool Start(const char* prefix = "host_connection_") noexcept {
    try {
        output.open(prefix + std::to_string(Timestamp()) + ".log", std::ios::app);
        remaining = 8192;
        return output.is_open();
    } catch (...) {
        return false;
    }
}

template<class... Values>
void Event(const char* name, Values... values) noexcept {
    try {
        std::lock_guard lock(mutex);
        if (!output.is_open() || !remaining) return;
        output << Timestamp() << ' ' << name;
        ((output << ' ' << values), ...);
        output << '\n';
        if (!--remaining) output << Timestamp() << " log_limit_reached\n";
        output.flush();
    } catch (...) {
        // A diagnostic failure must not interrupt a connection.
    }
}
}
