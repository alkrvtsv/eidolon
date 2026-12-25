#pragma once

#include <array>
#include <cstring>

// Keep only the most recently queued interleaved samples, in playback order.
template<size_t Capacity>
struct PcmTail {
    static_assert(Capacity > 0);
    std::array<float, Capacity> samples{};
    size_t count{};

    void Append(const float* data, size_t size) noexcept {
        if (size >= Capacity) {
            data += size - Capacity;
            size = Capacity;
        }
        if (count > Capacity - size) {
            const size_t keep = Capacity - size;
            std::memmove(samples.data(), samples.data() + count - keep, keep * sizeof(float));
            count = keep;
        }
        std::memcpy(samples.data() + count, data, size * sizeof(float));
        count += size;
    }
};
