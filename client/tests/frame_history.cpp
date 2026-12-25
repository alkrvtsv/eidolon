#include "decoder/frame_history.h"

namespace {
struct Sample {
    uint64_t assemblyIndex;
    uint64_t generation;
    uint32_t timestamp;
};

constexpr bool CheckDelayedOutput() {
    FrameHistory<Sample, 2> history;
    history.Store({1, 7, UINT32_MAX});
    history.Store({2, 7, 0});
    const auto* delayed = history.Find(1, 7);
    if (!delayed || delayed->timestamp != UINT32_MAX) return false;
    if (history.Find(1, 8) || history.Find(0, 7) || history.Find(INT64_MIN, 7)) return false;
    history.Store({3, 7, 9});
    return !history.Find(1, 7) && history.Find(2, 7)->timestamp == 0 &&
           history.Find(3, 7)->timestamp == 9;
}

static_assert(CheckDelayedOutput());
}
