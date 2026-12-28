#include "capture/desktop_frame.h"
#include "capture/frame_pacer.h"

using namespace std::chrono_literals;

// Model 10 seconds of capture notifications and the timeout polls between them.
// Odd frames can arrive slightly early. No GPU or wall-clock sleeps are needed.
static int CountFrames(FramePacer pacer, uint32_t fps, int sourceHz, int earlyUs) {
    using Frame = DesktopFrame<int*>;
    Frame frame;
    auto lastEncode = 0us;
    auto previous = 0us;
    int count = 0;
    auto poll = [&](std::chrono::microseconds now) {
        const auto elapsed = now - lastEncode;
        if (frame.Select(elapsed, pacer.Interval(fps), false) != Frame::Action::Encode) return;
        pacer.OnEncoded(fps, elapsed);
        frame.Encoded();
        lastEncode = now;
        ++count;
    };
    for (int i = 1; i <= sourceHz * 10; ++i) {
        const auto arrival = 1us * (i * 1'000'000LL / sourceHz - (i % 2) * earlyUs);
        for (auto tick = previous + FramePacer::CaptureTimeout; tick < arrival; tick += FramePacer::CaptureTimeout) {
            poll(tick);
        }
        frame.Update(&i, 0.0);
        poll(arrival);
        previous = arrival;
    }
    return count;
}

int main() {
    FramePacer pacer;
    if (pacer.Interval(60) != 16666us || pacer.Interval(120) != 8333us) return 1;
    pacer.OnEncoded(120, 9300us);
    if (pacer.Interval(120) != 7366us || pacer.Interval(60) != 16666us) return 2;
    for (int source : {60, 100, 120, 144}) {
        for (int early : {0, 150}) {
            if (CountFrames({}, 60, source, early) != 600) return 3;
            if (CountFrames(pacer, 60, source, early) != 600) return 4;
            if (source >= 120 && CountFrames({}, 120, source, early) != 1200) return 5;
        }
    }
    pacer.OnEncoded(60, 20ms);
    if (pacer.Interval(60) != 14666us) return 6;
    pacer.OnEncoded(60, 100ms);
    if (pacer.Interval(60) != 16666us) return 7;
    pacer.OnEncoded(60, 16665us);
    if (pacer.Interval(60) != 16666us) return 8;
    return 0;
}
