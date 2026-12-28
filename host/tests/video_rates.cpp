#include "network/video_rates.h"

// Model one feedback report every 200 ms, with no network or encoder delays.
static bool CheckLossBurst(int lossyReports, uint32_t minimumBps, int cleanReports) {
    using namespace std::chrono_literals;
    VideoRateController controller;
    VideoRateController::Clock::time_point now{};
    controller.BeginSession(now);
    ClientConfigMessage config;
    config.refreshRate = 120;
    config.maxBitrateKbps = 50'000;
    controller.Configure(config, now);
    auto report = [&](float loss) {
        now += 200ms;
        controller.OnFeedback(loss, now);
        return controller.Target().bitrateBps;
    };
    constexpr uint32_t ceiling = 50'000'000;
    for (int i = 0; i < 45; ++i) report(0);
    if (controller.Target().bitrateBps != ceiling) return false;
    for (int i = 0; i < lossyReports; ++i) {
        if (report(0.10f) < minimumBps || controller.Target().fps != (i < 11 ? 120u : 60u)) return false;
    }
    if (controller.Target().bitrateBps != minimumBps) return false;
    for (int i = 1; i < cleanReports; ++i) {
        const auto expectedFps = lossyReports >= 12 && i < 16 ? 60u : 120u;
        if (report(0) >= ceiling || controller.Target().fps != expectedFps) return false;
    }
    return report(0) == ceiling && controller.Target().fps == 120;
}

static bool CheckPartialRecovery() {
    using namespace std::chrono_literals;
    VideoRateController controller;
    VideoRateController::Clock::time_point now{};
    ClientConfigMessage config;
    config.refreshRate = 120;
    config.maxBitrateKbps = 50'000;
    controller.BeginSession(now);
    controller.Configure(config, now);
    auto report = [&](float loss) {
        now += 200ms;
        controller.OnFeedback(loss, now);
        return controller.Target().bitrateBps;
    };
    for (int i = 0; i < 45; ++i) report(0);
    for (int i = 0; i < 12; ++i) report(0.10f);
    // After the outage the path can only sustain 20 Mbps. Model a 10% loss
    // report whenever a probe exceeds that limit.
    constexpr uint32_t capacity = 20'000'000;
    auto previous = controller.Target().bitrateBps;
    bool crossed = false;
    for (int i = 0; i < 60; ++i) {
        const bool overloaded = previous > capacity;
        const auto next = report(overloaded ? 0.10f : 0.0f);
        if (overloaded && next >= previous) return false;
        if (crossed && next > previous + 1'000'000) return false;
        if (next > capacity + 2'000'000) return false;
        if (next > capacity) crossed = true;
        previous = next;
    }
    return crossed;
}

static bool CheckRecoveryBoundaries() {
    using namespace std::chrono_literals;
    VideoRateController controller;
    VideoRateController::Clock::time_point now{};
    ClientConfigMessage config;
    config.maxBitrateKbps = 50'000;
    controller.BeginSession(now);
    controller.Configure(config, now);
    auto report = [&](float loss) {
        now += 200ms;
        controller.OnFeedback(loss, now);
        return controller.Target().bitrateBps;
    };
    for (int i = 0; i < 6; ++i) report(0);
    if (controller.Target().bitrateBps != 37'000'000) return false; // Startup is still additive.
    const auto low = report(0.10f);
    for (int i = 0; i < 5; ++i) report(0);
    now += 2s;
    if (report(0) != low + 2'000'000) return false; // Missing reports break the clean window.
    config.maxBitrateKbps = 34'000;
    controller.Configure(config, now);
    for (int i = 0; i < 6; ++i) report(0);
    if (controller.Target().bitrateBps != 34'000'000) return false;
    report(0.10f);
    controller.BeginSession(now);
    config.maxBitrateKbps = 50'000;
    controller.Configure(config, now);
    for (int i = 0; i < 6; ++i) report(0);
    return controller.Target().bitrateBps == 37'000'000;
}

static bool CheckFpsTransitions() {
    using namespace std::chrono_literals;
    VideoRateController controller;
    VideoRateController::Clock::time_point now{};
    ClientConfigMessage config;
    config.refreshRate = 120;
    config.maxBitrateKbps = 8'000;
    controller.BeginSession(now);
    controller.Configure(config, now);
    auto report = [&](float loss) {
        now += 200ms;
        return controller.OnFeedback(loss, now);
    };
    // At the bitrate floor an FPS-only change must still notify the host.
    for (int i = 0; i < 5; ++i) if (report(0.1f)) return false;
    now += 2s; // A gap in feedback cannot count as sustained loss.
    for (int i = 0; i < 5; ++i) if (report(0.1f)) return false;
    if (!report(0.1f) || controller.Target().fps != 60) return false;
    controller.Configure(config, now);
    if (controller.Target().fps != 60) return false;
    for (int i = 0; i < 15; ++i) if (report(0)) return false;
    if (report(0.02f)) return false;
    for (int i = 0; i < 15; ++i) if (report(0.01f)) return false;
    if (!report(0.01f) || controller.Target().fps != 120) return false;
    for (int i = 0; i < 24; ++i) if (report(0.1f)) return false;
    if (!report(0.1f) || controller.Target().fps != 60) return false;
    controller.BeginSession(now);
    controller.Configure(config, now);
    if (controller.Target().fps != 120) return false;
    config.refreshRate = 60;
    controller.Configure(config, now);
    for (int i = 0; i < 30; ++i) if (report(0.1f)) return false;
    if (controller.Target().fps != 60) return false;
    config.refreshRate = 144;
    controller.Configure(config, now);
    // Queued reports delivered together cannot substitute for elapsed time.
    for (int i = 0; i < 20; ++i) if (controller.OnFeedback(0.1f, now)) return false;
    for (int i = 0; i < 4; ++i) if (report(0.1f)) return false;
    if (!report(0.1f) || controller.Target().fps != 72) return false;
    for (int i = 0; i < 15; ++i) if (report(0)) return false;
    now += 1s;
    if (report(0) || controller.Target().fps != 72) return false;
    config.refreshRate = 30;
    controller.Configure(config, now);
    return controller.Target().fps == 30;
}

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
    if (!CheckLossBurst(1, 42'500'000, 15)) return 15;
    if (!CheckLossBurst(12, 8'000'000, 66)) return 16;
    if (!CheckFpsTransitions()) return 17;
    if (!CheckPartialRecovery()) return 18;
    if (!CheckRecoveryBoundaries()) return 19;
    return 0;
}
