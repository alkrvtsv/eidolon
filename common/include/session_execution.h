#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>

class SessionGate {
public:
    class Operation {
    public:
        explicit Operation(std::shared_ptr<SessionGate> gate) : gate_(std::move(gate)) {
            if (gate_) {
                std::lock_guard lock(gate_->mutex_);
                if (gate_->open_) {
                    ++gate_->active_;
                    admitted_ = true;
                }
            }
        }

        ~Operation() {
            if (admitted_) {
                std::lock_guard lock(gate_->mutex_);
                if (--gate_->active_ == 0) {
                    gate_->idle_.notify_all();
                }
            }
        }

        Operation(const Operation&) = delete;
        Operation& operator=(const Operation&) = delete;
        explicit operator bool() const noexcept { return admitted_; }

    private:
        std::shared_ptr<SessionGate> gate_;
        bool admitted_{false};
    };

    void Retire() {
        std::unique_lock lock(mutex_);
        open_ = false;
        idle_.wait(lock, [this] { return active_ == 0; });
    }

    template <typename Callback>
    static auto Guard(const std::shared_ptr<SessionGate>& gate, Callback callback) {
        return [weak = std::weak_ptr(gate), callback = std::move(callback)](auto... args) {
            if (Operation operation(weak.lock()); operation) {
                std::invoke(callback, std::move(args)...);
            }
        };
    }

private:
    std::mutex mutex_;
    std::condition_variable idle_;
    std::size_t active_{0};
    bool open_{true};
};

class SessionExecutor {
public:
    static constexpr std::size_t MAX_PENDING_OPERATIONS = 256;

    ~SessionExecutor() { Stop(); }

    void Start(std::function<void()> closeSession, std::function<void()> onDeadline = {}) {
        auto mailbox = std::make_shared<Mailbox>();
        worker_ = std::thread([mailbox, closeSession = std::move(closeSession), onDeadline = std::move(onDeadline)] {
            std::deque<std::function<void()>> discarded;
            for (;;) {
                std::function<void()> task;
                bool stopping;
                bool deadlineDue = false;
                {
                    std::unique_lock lock(mailbox->mutex);
                    while (!mailbox->stopping && !mailbox->overflow && mailbox->tasks.empty()) {
                        const auto deadline = mailbox->deadline;
                        if (!deadline) {
                            mailbox->ready.wait(lock);
                        } else if (*deadline > std::chrono::steady_clock::now()) {
                            mailbox->ready.wait_until(lock, *deadline);
                        } else {
                            break;
                        }
                    }
                    stopping = mailbox->stopping;
                    if (stopping || mailbox->overflow) {
                        discarded.swap(mailbox->tasks);
                        mailbox->deadline.reset();
                    } else if (mailbox->deadline && *mailbox->deadline <= std::chrono::steady_clock::now()) {
                        mailbox->deadline.reset();
                        deadlineDue = true;
                    } else {
                        task = std::move(mailbox->tasks.front());
                        mailbox->tasks.pop_front();
                    }
                }

                if (task || deadlineDue) {
                    try {
                        if (task) task();
                        else if (onDeadline) onDeadline();
                    } catch (const std::exception& error) {
                        std::cerr << "[WebRTC] Session operation failed: " << error.what() << '\n';
                        closeSession();
                    }
                } else {
                    if (!stopping) {
                        std::cerr << "[WebRTC] Session control queue exhausted\n";
                    }
                    closeSession();
                    discarded.clear();
                    if (stopping) {
                        return;
                    }
                    std::lock_guard lock(mailbox->mutex);
                    mailbox->overflow = false;
                }
            }
        });
        mailbox_.store(std::move(mailbox));
    }

    void ScheduleEarlier(std::chrono::steady_clock::time_point deadline) {
        if (auto mailbox = mailbox_.load()) {
            {
                std::lock_guard lock(mailbox->mutex);
                if (mailbox->stopping || mailbox->overflow ||
                    (mailbox->deadline && *mailbox->deadline <= deadline)) return;
                mailbox->deadline = deadline;
            }
            mailbox->ready.notify_one();
        }
    }

    void CancelDeadline() {
        if (auto mailbox = mailbox_.load()) {
            {
                std::lock_guard lock(mailbox->mutex);
                mailbox->deadline.reset();
            }
            mailbox->ready.notify_one();
        }
    }

    void Stop() {
        if (auto mailbox = mailbox_.exchange(nullptr)) {
            {
                std::lock_guard lock(mailbox->mutex);
                mailbox->stopping = true;
            }
            mailbox->ready.notify_one();
            worker_.join();
        }
    }

    template <typename Callback>
    auto Bind(const std::shared_ptr<SessionGate>& gate, Callback callback) const {
        return SessionGate::Guard(gate, Bind(SessionGate::Guard(gate, std::move(callback))));
    }

    template <typename Callback>
    auto Bind(Callback callback) const {
        return [weak = std::weak_ptr(mailbox_.load()), callback = std::move(callback)](auto... args) {
            if (auto mailbox = weak.lock()) {
                {
                    std::lock_guard lock(mailbox->mutex);
                    if (mailbox->stopping || mailbox->overflow) {
                        return;
                    }
                    if (mailbox->tasks.size() == MAX_PENDING_OPERATIONS) {
                        mailbox->overflow = true;
                    } else {
                        mailbox->tasks.emplace_back([callback, args = std::make_tuple(std::move(args)...)]() mutable {
                            std::apply(callback, std::move(args));
                        });
                    }
                }
                mailbox->ready.notify_one();
            }
        };
    }

private:
    struct Mailbox {
        std::mutex mutex;
        std::condition_variable ready;
        std::deque<std::function<void()>> tasks;
        std::optional<std::chrono::steady_clock::time_point> deadline;
        bool overflow{false};
        bool stopping{false};
    };

    std::atomic<std::shared_ptr<Mailbox>> mailbox_;
    std::thread worker_;
};

template <typename Transport>
void CloseSessionTransport(std::shared_ptr<Transport> transport) noexcept {
    if (transport) {
        try {
            transport->resetCallbacks();
            transport->close();
        } catch (const std::exception& error) {
            std::cerr << "[WebRTC] Transport close failed: " << error.what() << '\n';
        }
    }
}
