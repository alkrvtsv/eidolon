#include "signaling_client.h"
#include "connection_log.h"
#include "rtc_send.h"
#include "signaling_message.h"

using namespace std::chrono_literals;

SignalingClient::SignalingClient(std::string url, std::string role)
    : serverUrl_(std::move(url)), role_(std::move(role)) {}

SignalingClient::~SignalingClient() noexcept {
    Disconnect();
}

void SignalingClient::Connect() {
    if (started_) return;
    firstAttempt_ = true;
    delay_ = 500ms;
    fastRetryUntil_ = {};
    executor_.Start([this] { Close(true); }, [this] { Open(); });
    started_ = true;
    executor_.ScheduleEarlier(std::chrono::steady_clock::now());
}

void SignalingClient::Disconnect() noexcept {
    executor_.Stop();
    started_ = false;
}

void SignalingClient::Open() {
    rtc::WebSocket::Configuration config;
    // Retry a stalled first handshake promptly, then allow slow links the full timeout.
    const bool firstClientAttempt = std::exchange(firstAttempt_, false) && role_ == "client";
    const auto timeout = firstClientAttempt || std::chrono::steady_clock::now() < fastRetryUntil_ ? 2s : 5s;
    config.connectionTimeout = timeout;
    ConnectionLog::Event("ws_connect", "timeout_s", timeout.count());
    config.pingInterval = 2s;
    config.maxOutstandingPings = 3;
    ws_ = std::make_shared<rtc::WebSocket>(config);
    const auto id = ++generation_;
    ws_->onOpen(executor_.Bind([this, id] {
        if (id != generation_) return;
        ConnectionLog::Event("ws_open");
        const auto message = MakeSignalingRegistration(role_).dump();
        if (TrySendRtc(*ws_, message, "Register signaling role") == RtcSendResult::Failed) {
            ConnectionLog::Event("register_send_failed");
            Close(true);
            return;
        }
        registered_ = true;
        ConnectionLog::Event("register_sent");
    }));
    ws_->onMessage(executor_.Bind([this, id](rtc::message_variant data) {
        if (id != generation_ || !registered_) return;
        if (auto* bin = std::get_if<rtc::binary>(&data)) {
            if (bin->empty() || bin->size() > ws_->maxMessageSize()) return;
            data = std::string(reinterpret_cast<const char*>(bin->data()), bin->size());
        }
        const auto& text = std::get<std::string>(data);
        if (text.empty() || text.size() > ws_->maxMessageSize()) return;
        const auto parsed = ParseSignalingMessage(text);
        const auto* type = FindSignalingString(parsed, "type");
        if (type && *type == "start_session") {
            sessionStarted_ = true;
            delay_ = 500ms;
        }
        if (onMessageReceived_) onMessageReceived_(text);
        if (type && *type == "protocol_error") Close(false);
    }));
    ws_->onClosed(executor_.Bind([this, id] {
        if (id != generation_) return;
        ConnectionLog::Event("ws_closed");
        Close(true);
    }));
    ws_->onError(executor_.Bind([this, id](std::string error) {
        if (id != generation_) return;
        // Only emit known categories, never raw library or peer-supplied text.
        const char* cause = "other";
        if (error == "Connection timed out") cause = "timeout";
        else if (error == "TCP connection failed") cause = "tcp";
        else if (error == "WebSocket connection failed") cause = "websocket";
        else if (error == "TLS connection failed") cause = "tls";
        else if (error == "Proxy connection failed") cause = "proxy";
        ConnectionLog::Event("ws_error", cause);
        Close(true);
    }));
    ws_->open(serverUrl_);
}

void SignalingClient::Close(bool retry) {
    ++generation_;
    CloseSessionTransport(std::move(ws_));
    if (std::exchange(registered_, false) && onDisconnect_) onDisconnect_();
    const auto now = std::chrono::steady_clock::now();
    if (std::exchange(sessionStarted_, false)) fastRetryUntil_ = now + 60s;
    if (!retry) return;
    const auto pause = now < fastRetryUntil_ ? 500ms : delay_;
    ConnectionLog::Event("ws_retry_ms", pause.count());
    executor_.ScheduleEarlier(now + pause);
    delay_ = (std::min)(pause * 2, 5000ms);
}

void SignalingClient::SendText(const std::string& message) {
    executor_.Bind([this](std::string text) {
        if (!registered_) return;
        if (!ws_->isOpen() || TrySendRtc(*ws_, std::move(text), "Send signaling message") == RtcSendResult::Failed) {
            ConnectionLog::Event("ws_send_failed");
            Close(true);
        }
    })(message);
}
