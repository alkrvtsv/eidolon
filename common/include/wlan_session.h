#pragma once

#include <rtc/peerconnection.hpp>
#include <thread>

class WlanSession {
public:
    enum class Role { Host, Client };

    explicit WlanSession(Role role) noexcept : role_(role) {}
    WlanSession(const WlanSession&) = delete;
    WlanSession& operator=(const WlanSession&) = delete;

    void Start(rtc::PeerConnection& peer) noexcept;
    void Stop() noexcept;

private:
    Role role_;
    std::jthread worker_;
};
