#include "network/video_rates.h"

int main() {
    using namespace std::chrono_literals;
    const VideoRateController::Clock::time_point start{};
    VideoRateController controller;
    auto bps = [&] { return controller.Target().bitrateBps; };
    if (bps() != 35'000'000 || bps() != VideoRates{}.bitrateBps) return 1;
    controller.BeginSession(start);
    if (controller.OnFeedback(0, start + 1s)) return 2;
    ClientConfigMessage config;
    config.refreshRate = 120;
    config.maxBitrateKbps = 50'000;
    controller.Configure(config, start + 1s);
    if (controller.Target().fps != 120 || bps() != 35'000'000) return 3;
    if (controller.OnFeedback(0, start + 1499ms)) return 4;
    // Both control channel open and peer connection can send the same config.
    controller.Configure(config, start + 1499ms);
    if (!controller.OnFeedback(0, start + 1500ms) || bps() != 36'000'000) return 5;
    if (controller.OnFeedback(0.05f, start + 2s)) return 6;
    if (!controller.OnFeedback(0.06f, start + 2s) || bps() != 30'600'000) return 7;
    if (controller.OnFeedback(0, start + 2499ms)) return 8;

    controller.BeginSession(start + 3s);
    if (bps() != 35'000'000 || controller.Target().fps != 120) return 9;
    if (controller.OnFeedback(0, start + 4s)) return 10;
    config.maxBitrateKbps = 5'000;
    controller.Configure(config, start + 4s);
    if (bps() != 5'000'000 || controller.OnFeedback(0.2f, start + 5s)) return 11;
    config.maxBitrateKbps = 5'500;
    controller.Configure(config, start + 6s);
    if (bps() != 5'000'000 || !controller.OnFeedback(0, start + 6500ms) || bps() != 5'500'000) return 12;
    config.maxBitrateKbps = 50'000;
    controller.Configure(config, start + 6600ms);
    if (controller.OnFeedback(0.1f, start + 6700ms) || bps() != 5'500'000) return 14;
    controller.BeginSession(start + 7s);
    config.maxBitrateKbps = 0;
    config.refreshRate = 0;
    controller.Configure(config, start + 7s);
    if (bps() != 35'000'000 || controller.Target().fps != 60) return 13;
    return 0;
}
