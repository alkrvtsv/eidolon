#include "decoder/video_queue_policy.h"
#include "spsc_queue.h"

using namespace std::chrono_literals;

int main() {
    using Clock = std::chrono::steady_clock;
    constexpr auto start = Clock::time_point{};
    static_assert(VIDEO_QUEUE_AGE_LIMIT == 50ms);
    SPSCQueue<unsigned, VIDEO_QUEUE_DEPTH_LIMIT> queue;
    // Two pending frames and the 14-frame burst observed at 389.961 s.
    for (unsigned i = 0; i < 16; ++i) {
        if (!queue.Push(i)) return 1;
    }
    if (queue.Push(16)) return 2;
    VideoCatchUp catchUp;
    for (unsigned i = 0; i < 16; ++i) {
        unsigned value{};
        if (!queue.Pop(value) || value != i) return 3;
        // All frames reach the decoder in order. Only presentation may be skipped.
        if (catchUp.ShouldSkipPresent(queue.Size(), start + i * 400us) != (i < 15)) return 4;
    }
    if (!queue.Empty()) return 5;
    catchUp = {};
    if (catchUp.ShouldSkipPresent(1, start)) return 6;
    if (!catchUp.ShouldSkipPresent(14, start)) return 7;
    if (catchUp.ShouldSkipPresent(8, start + 8ms)) return 8;

    // Keep two frames pending while both indices wrap. A failed push must
    // neither overwrite an older frame nor consume the next free slot.
    unsigned next = 0;
    unsigned expected = 0;
    auto drain = [&](size_t remaining) {
        while (queue.Size() > remaining) {
            unsigned value{};
            if (!queue.Pop(value) || value != expected++) return false;
        }
        return queue.Size() == remaining;
    };
    if (!queue.Push(next++) || !queue.Push(next++)) return 9;
    for (unsigned round = 0; round < 64; ++round) {
        const unsigned burst = 13 + round % 4;
        for (unsigned i = 0; i < burst; ++i) {
            const bool fits = i < 14;
            if (queue.Push(next) != fits) return 10;
            if (fits) ++next;
        }
        if (queue.Size() != next - expected || !drain(2)) return 11;
    }
    if (!drain(0) || next != expected || !queue.Empty()) return 12;

    // A continuous producer can keep the backlog high even within 8 ms.
    catchUp = {};
    for (unsigned i = 0; i < 15; ++i) {
        if (!catchUp.ShouldSkipPresent(15, start + i * 100us)) return 13;
    }
    if (catchUp.ShouldSkipPresent(15, start + 1500us)) return 14;
    return 0;
}
