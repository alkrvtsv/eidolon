#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

template<class Timing, std::size_t Capacity>
class FrameHistory {
    static_assert(Capacity > 0);
    std::array<Timing, Capacity> entries_{};

public:
    constexpr void Store(const Timing& timing) {
        entries_[timing.assemblyIndex % Capacity] = timing;
    }

    constexpr const Timing* Find(int64_t pts, uint64_t generation) const {
        if (pts <= 0) return nullptr;
        const auto index = static_cast<uint64_t>(pts);
        const auto& timing = entries_[index % Capacity];
        return timing.assemblyIndex == index && timing.generation == generation ? &timing : nullptr;
    }
};
