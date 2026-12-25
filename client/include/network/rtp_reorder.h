#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>

// Called under the receive lock, both on packet arrival and on the session timer.
template<class Packet>
class RtpReorder {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    static constexpr auto Timeout = std::chrono::milliseconds(8);
    static constexpr std::size_t Capacity = 64;

    void Reset() {
        pending_.clear();
        expected_.reset();
        deadline_.reset();
    }

    std::optional<Time> Deadline() const { return deadline_; }

    // Extend the sequence before inserting, so the map has a strict ordering at wrap.
    // The return value counts newly buffered out-of-order packets only.
    bool Insert(uint16_t seq, Time arrival, Packet packet) {
        if (!expected_) expected_ = seq;
        const auto distance = static_cast<uint16_t>(seq - static_cast<uint16_t>(*expected_));
        if (distance >= 0x8000u) return false;
        packet.arrivedAhead = distance != 0;
        const auto result = pending_.try_emplace(*expected_ + distance, arrival, std::move(packet));
        return result.second && distance != 0;
    }

    template<class Deliver, class Drop, class Request>
    void Drain(Time now, Deliver deliver, Drop drop, Request request) {
        while (!pending_.empty()) {
            auto it = pending_.begin();
            const auto missing = static_cast<uint16_t>(it->first - *expected_);
            if (missing != 0) {
                const bool newGap = !deadline_;
                if (newGap) {
                    // A second hole may already have waited behind the first one.
                    auto oldest = it->second.arrival;
                    for (const auto& entry : pending_) {
                        if (entry.second.arrival < oldest) oldest = entry.second.arrival;
                    }
                    deadline_ = oldest + Timeout;
                }
                if (now < *deadline_ && pending_.size() < Capacity) {
                    if (newGap) request(static_cast<uint16_t>(*expected_), missing, *deadline_);
                    return;
                }
                drop(static_cast<uint16_t>(*expected_), missing, now < *deadline_);
            }
            deliver(it->second.packet, !missing && deadline_.has_value() && pending_.size() > 16);
            *expected_ = it->first + 1;
            pending_.erase(it);
            deadline_.reset();
        }
    }

private:
    struct Entry {
        Time arrival;
        Packet packet;
    };
    std::map<uint64_t, Entry> pending_;
    std::optional<uint64_t> expected_;
    std::optional<Time> deadline_;
};
