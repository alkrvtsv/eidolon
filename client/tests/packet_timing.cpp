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
}
