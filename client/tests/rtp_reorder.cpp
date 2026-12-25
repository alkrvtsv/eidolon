#include "network/rtp_reorder.h"
#include "session_execution.h"
#include <future>
#include <fstream>
#include <iostream>
#include <vector>

using namespace std::chrono_literals;

namespace {
struct Packet {
    uint16_t seq;
    bool arrivedAhead{};
};

struct Test {
    RtpReorder<Packet> buffer;
    std::vector<uint16_t> output;
    unsigned lost{}, full{}, recovered{}, requests{};
    using Time = RtpReorder<Packet>::Time;

    void Drain(Time now) {
        buffer.Drain(now, [&](const Packet& p, bool deep) {
            output.push_back(p.seq);
            if (deep) ++recovered;
        }, [&](uint16_t, uint16_t n, bool capacity) {
            lost += n;
            if (capacity) ++full;
        }, [&](uint16_t, uint16_t, Time) { ++requests; });
    }

    void Receive(int seq, std::chrono::microseconds elapsed = 0us) {
        const auto now = Time{} + elapsed;
        if (buffer.Deadline() && *buffer.Deadline() <= now) Drain(now);
        const auto id = static_cast<uint16_t>(seq);
        buffer.Insert(id, now, Packet{id});
        Drain(now);
    }
};

bool Replay(int missing, int count, int delayUs) {
    Test t;
    t.Receive(missing - 1);
    // Only the two endpoints were timestamped. Model intervening packets as a burst.
    for (int i = 1; i <= count; ++i) t.Receive(missing + i);
    t.Receive(missing, std::chrono::microseconds(delayUs));
    if (t.lost || t.requests != 1 || t.recovered != 1 || t.buffer.Deadline() ||
        t.output.size() != static_cast<size_t>(count + 2)) return false;
    for (int i = 0; i < count + 2; ++i) {
        if (t.output[i] != static_cast<uint16_t>(missing - 1 + i)) return false;
    }
    return true;
}
}

int main(int argc, char** argv) {
    if (!Replay(34004, 16, 1615) || !Replay(0, 31, 7879) || !Replay(65535, 63, 7999)) return 1;
    Test t;
    t.Receive(10);
    t.Receive(12);
    t.Receive(12, 4ms);
    t.Drain(Test::Time{} + 7999us);
    if (t.lost || t.requests != 1 || t.output.size() != 1) return 2;
    t.Drain(Test::Time{} + 8ms);
    t.Receive(11, 9ms);
    if (t.lost != 1 || t.full || t.output != std::vector<uint16_t>{10,12}) return 3;
    Test burst;
    burst.Receive(0);
    for (int i = 2; i <= 65; ++i) burst.Receive(i);
    if (burst.lost != 1 || burst.full != 1 || burst.output.size() != 65) return 4;
    Test holes;
    holes.Receive(10);
    holes.Receive(12);
    holes.Receive(14, 1ms);
    holes.Receive(11, 7ms);
    if (holes.buffer.Deadline() != Test::Time{} + 9ms) return 5;
    holes.Drain(Test::Time{} + 9ms);
    if (holes.lost != 1 || holes.output.back() != 14) return 6;
    holes.Receive(16, 10ms);
    holes.buffer.Reset();
    holes.Receive(1, 11ms);
    if (holes.buffer.Deadline() || holes.output.back() != 1) return 7;
    // No further input after the gap. The real session timer must release packet 52.
    Test silent;
    std::promise<bool> done;
    auto result = done.get_future();
    SessionExecutor executor;
    executor.Start([] {}, [&] {
        silent.Drain(std::chrono::steady_clock::now());
        done.set_value(silent.lost == 1 && silent.output == std::vector<uint16_t>{50, 52});
    });
    const auto now = std::chrono::steady_clock::now();
    silent.buffer.Insert(50, now, Packet{50});
    silent.Drain(now);
    silent.buffer.Insert(52, now, Packet{52});
    silent.Drain(now);
    if (!silent.buffer.Deadline()) return 10;
    executor.ScheduleEarlier(*silent.buffer.Deadline());
    if (result.wait_for(2s) != std::future_status::ready || !result.get()) return 11;
    executor.Stop();

    if (argc == 2) {
        std::ifstream input(argv[1]);
        int seq{}, count{}, us{}, checked{};
        while (input >> seq >> count >> us) {
            if (!Replay(seq, count, us)) return 8;
            ++checked;
        }
        if (!checked || !input.eof()) return 9;
        std::cout << "Recovered test cases: " << checked << '\n';
    }
}
