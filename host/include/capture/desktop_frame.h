#pragma once

#include <chrono>
#include <utility>

// Keep the newest converted surface alive even across an FPS-only encoder restart.
template<class Surface>
class DesktopFrame {
public:
    enum class Action { Wait, Encode, Repeat };

    void Update(Surface surface, double conversionMs) {
        latest_ = std::move(surface);
        conversionMs_ = conversionMs;
        pending_ = true;
    }

    void Encoded() { pending_ = false; }
    double ConversionMs() const { return pending_ ? conversionMs_ : 0.0; }

    template<class Copy>
    void RestoreAfterRestart(Surface target, Copy copy) {
        if (!latest_) return;
        copy(target, latest_);
        Update(std::move(target), 0.0);
    }

    Action Select(std::chrono::microseconds elapsed, std::chrono::microseconds interval,
                  bool idrDue) const {
        if (!latest_) return Action::Wait;
        if (pending_) return elapsed >= interval || idrDue ? Action::Encode : Action::Wait;
        return idrDue || elapsed >= std::chrono::milliseconds(100) ? Action::Repeat : Action::Wait;
    }

private:
    Surface latest_{};
    double conversionMs_{};
    bool pending_{};
};
