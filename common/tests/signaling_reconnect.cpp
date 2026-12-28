#include <winsock2.h>
#include "signaling_client.h"
#include "signaling_message.h"
#include <rtc/websocketserver.hpp>

using namespace std::chrono_literals;

// Simulate a TCP connection that never completes the WebSocket handshake.
// Leave the first socket open while waiting for the client's next attempt.
static bool CheckStalledHandshake() {
    struct Socket {
        SOCKET value;
        ~Socket() { if (value != INVALID_SOCKET) closesocket(value); }
    };
    const Socket listener{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto* address = reinterpret_cast<sockaddr*>(&local);
    int length = sizeof(local);
    if (listener.value == INVALID_SOCKET || bind(listener.value, address, length) ||
        getsockname(listener.value, address, &length) || listen(listener.value, 2)) return false;
    auto acceptAttempt = [&] {
        fd_set readSet{};
        FD_SET(listener.value, &readSet);
        timeval timeout{4, 0};
        if (select(0, &readSet, nullptr, nullptr, &timeout) != 1) return INVALID_SOCKET;
        return accept(listener.value, nullptr, nullptr);
    };
    SignalingClient peer("ws://127.0.0.1:" + std::to_string(ntohs(local.sin_port)), "client");
    peer.Connect();
    const Socket first{acceptAttempt()};
    if (first.value == INVALID_SOCKET) return false;
    const auto start = std::chrono::steady_clock::now();
    const Socket second{acceptAttempt()};
    const auto elapsed = std::chrono::steady_clock::now() - start;
    peer.Disconnect();
    return second.value != INVALID_SOCKET && elapsed >= 2s && elapsed < 4s;
}

template<class Predicate>
bool WaitFor(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(10ms);
    }
    return true;
}

int CheckRole(const std::string& role) {
    using Socket = std::shared_ptr<rtc::WebSocket>;
    auto latest = std::make_shared<std::atomic<Socket>>();
    rtc::WebSocketServer::Configuration config;
    config.bindAddress = "127.0.0.1";
    config.port = 0;
    rtc::WebSocketServer server(config);
    server.onClient([latest](Socket socket) { latest->store(std::move(socket)); });

    std::atomic<int> drops{}, replies{};
    SignalingClient peer("ws://127.0.0.1:" + std::to_string(server.port()), role);
    peer.SetOnDisconnectCallback([&] { ++drops; });
    peer.SetOnMessageCallback([&](const std::string& text) {
        if (text == R"({"type":"start_session"})") ++replies;
    });
    peer.Connect();
    // Two intervening sockets close before start_session (old role still busy).
    std::chrono::steady_clock::time_point lost{};
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (!WaitFor([&] { return latest->load() != nullptr; })) return 1;
        const auto socket = latest->exchange(nullptr);
        if (!WaitFor([&] { return socket->availableAmount() > 0; })) return 2;
        const auto registration = socket->receive();
        if (!registration || ParseSignalingMessage(std::get<std::string>(*registration)) !=
                                 MakeSignalingRegistration(role)) return 3;
        if (attempt == 0 || attempt == 3) {
            socket->send(std::string(R"({"type":"start_session"})"));
            const int expected = attempt == 0 ? 1 : 2;
            if (!WaitFor([&] { return replies == expected; })) return 4;
            peer.SendText("test");
            if (!WaitFor([&] { return socket->availableAmount() > 0; })) return 5;
            const auto response = socket->receive();
            if (!response || std::get<std::string>(*response) != "test") return 6;
            if (attempt == 0) lost = std::chrono::steady_clock::now();
            else if (std::chrono::steady_clock::now() - lost > 3s) return 9;
        }
        socket->forceClose();
        if (!WaitFor([&] { return drops == attempt + 1; })) return 7;
    }
    peer.Disconnect();
    std::this_thread::sleep_for(700ms);
    if (latest->load() || drops != 4) return 8;
    return 0;
}

int main() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 10;
    const bool retried = CheckStalledHandshake();
    WSACleanup();
    if (!retried) return 11;
    if (const auto result = CheckRole("client")) return result;
    return CheckRole("host");
}
