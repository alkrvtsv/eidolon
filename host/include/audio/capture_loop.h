#pragma once

#include <chrono>

namespace AudioCapture {
enum class Wake { Timeout, DeviceChanged, Stop };
enum class Packet { Ready, Empty, DeviceLost };

// Keep all endpoint operations on the caller's thread. Check for a switch
// between packets even if the previous output keeps producing audio.
template<class Wait, class Open, class Read, class Close>
void Run(Wait wait, Open open, Read read, Close close) {
    using namespace std::chrono_literals;
    bool active = false;
    auto delay = 0ms;
    for (;;) {
        const auto wake = wait(delay);
        if (wake == Wake::Stop) break;
        if (active && wake == Wake::DeviceChanged) {
            close();
            active = false;
        }
        if (!active) {
            active = open();
            if (!active) {
                close(); // Release any partially initialized endpoint.
                delay = 1000ms;
                continue;
            }
        }
        const auto packet = read();
        if (packet == Packet::DeviceLost) {
            close();
            active = false;
            delay = 250ms;
        } else {
            delay = packet == Packet::Empty ? 2ms : 0ms;
        }
    }
    if (active) close();
}
}
