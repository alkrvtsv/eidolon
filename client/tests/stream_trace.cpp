#include "network/stream_trace.h"
#include "audio/pcm_tail.h"
#include <algorithm>
#include <sstream>
#include <string>

int main() {
    using namespace std::chrono_literals;
    PcmTail<4> tail;
    const float data[] = {1, 2, 3, 4, 5, 6};
    tail.Append(data, 2);
    tail.Append(data + 2, 3);
    if (tail.count != 4 || tail.samples != std::array<float, 4>{2, 3, 4, 5}) return 5;
    tail.Append(data, 6);
    if (tail.samples != std::array<float, 4>{3, 4, 5, 6}) return 6;
    const auto now = PacketTiming::Clock::now();
    StreamTrace trace;
    std::ostringstream out;
    trace.Start(out, now - 1s);
    trace.RecordVideo({now - 50ms, 0, 65535, 1, 1}, 9, false, false, 0);
    trace.RecordVideo({now, 1, 0, 2, 48}, 9, false, true, 3);
    trace.RecordVideo({now, 2, 1, 0, 1, 0.125}, 9, false, false, 3);
    trace.RecordAudio(now, 120, true, true);
    trace.Drain(out, now);
    trace.GapRecovered();
    trace.GapExpired(false);
    trace.GapExpired(true);
    trace.GapExpired(true);
    trace.WatchdogExpired();
    trace.RequestQueued();
    trace.Drain(out, now + 500ms, true);

    std::istringstream input(out.str());
    std::string line;
    unsigned rows = 0;
    while (std::getline(input, line)) {
        if (std::count(line.begin(), line.end(), ',') != 20) return 1;
        ++rows;
    }
    const auto log = out.str();
    if (rows != 6 || log.find(",0.125,,,") == std::string::npos || !log.ends_with(",1,1,2,1,1,0\n") || log.find("1000000,rtp,9,1,0,2,48,0,1,3,") == std::string::npos ||
        log.find("1000000,audio,,,,,,,,,120,1,1,") == std::string::npos ||
        log.find("1500000,stop") == std::string::npos) return 2;

    std::ostringstream overflow;
    trace.Start(overflow, now);
    for (int i = 0; i < 1025; ++i) trace.RecordAudio(now, 0, false, true);
    trace.Drain(overflow, now, true);
    if (!overflow.str().ends_with(",1\n")) return 3;

    trace.RecordAudio(now, 10, false, true);
    std::ostringstream restart;
    trace.Start(restart, now);
    trace.Drain(restart, now, true);
    if (restart.str().find(",audio,") != std::string::npos ||
        !restart.str().ends_with(",0\n")) return 4;
    return 0;
}
