#include "capture/desktop_frame.h"

int main() {
    using namespace std::chrono_literals;
    using Frame = DesktopFrame<int*>;
    using Action = Frame::Action;
    Frame frame;
    int old = 1, early = 2, newest = 3, restarted = 0;
    frame.Update(&old, 0.1);
    frame.Encoded();
    frame.Update(&early, 0.2);
    if (frame.Select(8200us, 8333us, false) != Action::Wait) return 1;
    if (frame.Select(8333us, 8333us, false) != Action::Encode) return 2;
    if (frame.Select(10200us, 8333us, false) != Action::Encode) return 3;
    frame.Encoded();
    if (frame.Select(99ms, 8333us, false) != Action::Wait) return 4;
    if (frame.Select(100ms, 8333us, false) != Action::Repeat) return 5;

    // No new DXGI frame after the client changes the encoder from 60 to 120 FPS.
    if (frame.Select(2ms, 8333us, true) != Action::Repeat) return 12;
    // If live reconfiguration failed, the new slot needs a copy instead.
    auto copy = [](int* dst, int* src) { *dst = *src; };
    frame.RestoreAfterRestart(&restarted, copy);
    if (restarted != early || frame.Select(2ms, 8333us, true) != Action::Encode) return 6;
    frame.Encoded();
    frame.Update(&early, 0.2);
    frame.Update(&newest, 0.3);
    if (frame.Select(8ms, 8333us, false) != Action::Wait) return 9;
    if (frame.Select(9ms, 8333us, false) != Action::Encode || frame.ConversionMs() != 0.3) return 10;
    // A transient encode failure must leave the latest update pending.
    if (frame.Select(100ms, 8333us, false) != Action::Encode) return 11;
    frame.RestoreAfterRestart(&restarted, copy);
    if (restarted != newest || frame.Select(10ms, 8333us, false) != Action::Encode) return 7;

    // Access loss invalidates all surfaces, including unsent updates.
    frame = {};
    restarted = 0;
    frame.RestoreAfterRestart(&restarted, copy);
    if (restarted || frame.Select(1s, 8333us, true) != Action::Wait) return 8;
    return 0;
}
