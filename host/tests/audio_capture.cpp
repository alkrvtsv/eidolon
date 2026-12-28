#include "audio/capture_loop.h"

#include <iostream>
#include <string>
#include <vector>

int main() {
    using namespace AudioCapture;
    using namespace std::chrono_literals;
    using Delays = std::vector<std::chrono::milliseconds>;
    Delays waits;
    std::string events;
    int opens = 0;
    int reads = 0;
    auto close = [&] { events += 'C'; };
    Run([&](auto delay) {
            waits.push_back(delay);
            if (waits.size() == 2) return Wake::DeviceChanged;
            return waits.size() >= 6 ? Wake::Stop : Wake::Timeout;
        },
        [&] { events += 'O'; return ++opens != 3; },
        [&] {
            events += 'R';
            switch (++reads) {
            case 2: return Packet::Empty;
            case 3: return Packet::DeviceLost;
            default: return Packet::Ready;
            }
        }, close);
    if (events != "ORCORRCOCORC" || waits != Delays{0ms, 0ms, 2ms, 250ms, 1000ms, 0ms}) {
        std::cerr << "Live switch or recovery failed: " << events << '\n';
        return 1;
    }

    // Both a notification and stop must interrupt a failed open's retry delay.
    events.clear();
    waits.clear();
    Run([&](auto delay) {
            waits.push_back(delay);
            if (waits.size() == 1) return Wake::Timeout;
            return waits.size() == 2 ? Wake::DeviceChanged : Wake::Stop;
        },
        [&] { events += 'O'; return false; },
        [&] { events += 'R'; return Packet::Empty; }, close);
    if (events != "OCOC" || waits != Delays{0ms, 1000ms, 1000ms}) {
        std::cerr << "Retry interruption failed: " << events << '\n';
        return 1;
    }
    std::cout << "Audio capture recovery passed\n";
}
