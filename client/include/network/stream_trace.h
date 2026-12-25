#pragma once

#include "network/packet_timing.h"
#include "spsc_queue.h"
#include <atomic>
#include <ostream>

// Each channel has one producer. Only the SDL event loop drains the queues.
class StreamTrace {
    using Clock = PacketTiming::Clock;
    struct Video {
        PacketTiming timing;
        uint32_t timestamp;
        bool marker;
        bool waiting;
        uint64_t lost;
    };
    struct Audio {
        Clock::time_point arrival;
        double queuedMs;
        bool cleared;
        bool ok;
        double processingMs;
    };
    SPSCQueue<Video, 4096> video_;
    SPSCQueue<Audio, 1024> audio_;
    std::atomic<bool> enabled_{false};
    std::atomic<uint64_t> drops_{0};
    std::atomic<uint64_t> watchdogs_{0};
    std::atomic<uint64_t> requests_{0};
    std::atomic<uint64_t> recovered_{0}, expired_{0}, full_{0};
    Clock::time_point start_{};
    Clock::time_point nextTick_{};

    auto Elapsed(Clock::time_point at) const {
        return std::chrono::duration_cast<std::chrono::microseconds>(at - start_).count();
    }

public:
    void GapRecovered() { ++recovered_; }
    void GapExpired(bool full) {
        if (full) ++full_;
        else ++expired_;
    }
    void WatchdogExpired() { ++watchdogs_; }
    void RequestQueued() { ++requests_; }

    void Start(std::ostream& out, Clock::time_point start) {
        start_ = nextTick_ = start;
        drops_.store(0);
        out << "elapsed_us,event,rtp_timestamp,seq,prev_seq,prev_callback_ms,idle_ms,marker,waiting_idr,lost_total,"
               "audio_before_ms,audio_cleared,audio_ok,audio_processing_ms,feedback_ms,gap_recovered_16_total,gap_timeout_total,gap_capacity_total,watchdogs_total,idr_requests_total,trace_drops\n";
        enabled_.store(true);
    }

    void RecordVideo(const PacketTiming& t, uint32_t timestamp, bool marker, bool waiting, uint64_t lost) {
        if (!enabled_.load(std::memory_order_relaxed)) return;
        // Keep frame boundaries, discontinuities and long gaps even inside a frame.
        if (!marker && t.feedbackMs < 0 && t.previousSequence >= 0 &&
            static_cast<uint16_t>(t.previousSequence + 1) == t.sequence &&
            t.previousCallbackMs + t.idleMs < 5.0) return;
        if (!video_.Push({t, timestamp, marker, waiting, lost})) ++drops_;
    }

    void RecordAudio(Clock::time_point at, double queuedMs, bool cleared, bool ok) {
        if (!enabled_.load(std::memory_order_relaxed)) return;
        const double processing = std::chrono::duration<double, std::milli>(Clock::now() - at).count();
        if (!audio_.Push({at, queuedMs, cleared, ok, processing})) ++drops_;
    }

    void Drain(std::ostream& out, Clock::time_point now, bool stop = false) {
        if (stop) enabled_.store(false);
        else if (now < nextTick_) return;
        nextTick_ = now + std::chrono::milliseconds(50);
        Video v;
        for (auto n = video_.Size(); n && video_.Pop(v); --n) {
            const auto& t = v.timing;
            if (t.arrival < start_) continue;
            out << Elapsed(t.arrival) << ",rtp," << v.timestamp << ',' << t.sequence << ','
                << t.previousSequence << ',' << t.previousCallbackMs << ',' << t.idleMs << ','
                << v.marker << ',' << v.waiting << ',' << v.lost << ",,,,," << t.feedbackMs << ",,,,,,\n";
        }
        Audio a;
        for (auto n = audio_.Size(); n && audio_.Pop(a); --n) {
            if (a.arrival < start_) continue;
            out << Elapsed(a.arrival) << ",audio,,,,,,,,," << a.queuedMs << ',' << a.cleared
                << ',' << a.ok << ',' << a.processingMs << ",,,,,,,\n";
        }
        out << Elapsed(now) << (stop ? ",stop" : ",tick") << ",,,,,,,,,,,,,," << recovered_.load()
            << ',' << expired_.load() << ',' << full_.load() << ',' << watchdogs_.load()
            << ',' << requests_.load() << ',' << drops_.load() << '\n';
    }
};
