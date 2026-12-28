#include "network/packet_timing.h"

namespace {
constexpr bool CheckPacketTiming() {
    using namespace std::chrono_literals;
    const PacketTiming::Clock::time_point start{};
    const PacketTiming previous{start, UINT16_MAX};
    PacketTiming next{start + 85ms, 0};
    if (next.previousSequence != -1 || next.idleMs != -1) return false;
    next.IncludePrevious(previous, start + 86ms);
    if (next.previousSequence != -1) return false;
    next.IncludePrevious(previous, start + 1ms);
    if (next.previousSequence != UINT16_MAX || next.previousCallbackMs != 1 || next.idleMs != 84) return false;
    next.IncludePrevious(previous, start + 84ms);
    return next.previousCallbackMs == 84 && next.idleMs == 1;
}
static_assert(CheckPacketTiming());

constexpr bool CheckFrameCadence() {
    using namespace std::chrono_literals;
    FrameCadence cadence;
    const PacketTiming::Clock::time_point start{};
    if (cadence.Observe(start, 0, 1).intervalMs != 0) return false;
    // 120 -> 60 FPS, then an idle desktop repeat. All arrive on time.
    if (cadence.Observe(start + 8333us, 750, 1).jitterMs > 0.001f) return false;
    if (cadence.Observe(start + 25ms, 2250, 1).jitterMs > 0.001f) return false;
    if (cadence.Observe(start + 125ms, 11250, 1).jitterMs != 0) return false;
    // A late frame followed by a shorter interval has the same absolute deviation.
    if (cadence.Observe(start + 145ms, 12150, 1).jitterMs != 10) return false;
    if (cadence.Observe(start + 155ms, 13950, 1).jitterMs != 10) return false;
    if (cadence.Observe(start + 1s, UINT32_MAX - 899, 2).intervalMs != 0) return false;
    if (cadence.Observe(start + 1012ms, 0, 2).jitterMs != 2) return false;
    if (cadence.Observe(start + 1022ms, 0, 2).jitterMs != 0) return false;
    return cadence.Observe(start + 1032ms, UINT32_MAX, 2).jitterMs == 0;
}
static_assert(CheckFrameCadence());
}
