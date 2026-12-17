#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <wlanapi.h>
#include "wlan_session.h"
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace {
class Log {
public:
    explicit Log(WlanSession::Role role) noexcept {
        const auto path = role == WlanSession::Role::Host ? "wlan_host.log" : "wlan_client.log";
        if (fopen_s(&file_, path, "a") != 0) std::fprintf(stderr, "[WLAN] Cannot open %s\n", path);
    }

    ~Log() {
        if (file_) std::fclose(file_);
    }

    void Write(const char* operation, DWORD status, long value = -1) const noexcept {
        SYSTEMTIME t{};
        GetSystemTime(&t);
        auto* output = file_ ? file_ : stderr;
        std::fprintf(output, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ %s status=%lu value=%ld\n",
                     t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                     operation, status, value);
        std::fflush(output);
    }

private:
    FILE* file_ = nullptr;
};

bool IsPhysical(const MIB_IF_ROW2& row) noexcept {
    return row.OperStatus == IfOperStatusUp && row.InterfaceAndOperStatusFlags.HardwareInterface &&
           !row.InterfaceAndOperStatusFlags.FilterInterface && row.Type != IF_TYPE_SOFTWARE_LOOPBACK;
}

const MIB_IF_ROW2* SelectRadio(const MIB_IF_TABLE2& table, DWORD route) noexcept {
    const MIB_IF_ROW2* direct = nullptr;
    const MIB_IF_ROW2* radio = nullptr;
    unsigned active = 0;
    for (ULONG i = 0; i < table.NumEntries; ++i) {
        const auto& row = table.Table[i];
        if (row.InterfaceIndex == route) direct = &row;
        if (!IsPhysical(row)) continue;
        ++active;
        if (row.Type == IF_TYPE_IEEE80211) radio = &row;
    }
    if (!direct || direct->OperStatus != IfOperStatusUp) return nullptr;
    if (direct->Type == IF_TYPE_IEEE80211) return direct;
    if (IsPhysical(*direct) || direct->Type == IF_TYPE_SOFTWARE_LOOPBACK) return nullptr;
    return active == 1 ? radio : nullptr;
}

std::optional<GUID> FindRadio(const std::string& remote, const Log& log) noexcept {
    SOCKADDR_INET address{};
    if (InetPtonA(AF_INET, remote.c_str(), &address.Ipv4.sin_addr) == 1) {
        address.si_family = AF_INET;
    } else if (InetPtonA(AF_INET6, remote.c_str(), &address.Ipv6.sin6_addr) == 1) {
        address.si_family = AF_INET6;
    } else {
        log.Write("peer_address_unavailable", ERROR_INVALID_ADDRESS);
        return {};
    }
    DWORD route{};
    auto status = GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&address), &route);
    if (status != NO_ERROR) {
        log.Write("route", status);
        return {};
    }
    MIB_IF_TABLE2* raw = nullptr;
    status = GetIfTable2(&raw);
    if (status != NO_ERROR) {
        log.Write("interfaces", status);
        return {};
    }
    std::unique_ptr<MIB_IF_TABLE2, decltype(&FreeMibTable)> table(raw, FreeMibTable);
    const auto* radio = SelectRadio(*table, route);
    if (!radio) {
        log.Write("no_unambiguous_wifi", NO_ERROR, route);
        return {};
    }
    log.Write(radio->InterfaceIndex == route ? "direct_wifi" : "virtual_route_single_wifi",
              NO_ERROR, radio->InterfaceIndex);
    return radio->InterfaceGuid;
}

struct Setting {
    WLAN_INTF_OPCODE opcode;
    BOOL desired;
    const char* name;
    BOOL original = FALSE;
    bool valid = false;
    bool changed = false;
};

struct Radio {
    const Log& log;
    GUID id;
    HANDLE handle = nullptr;
    Setting streaming{wlan_intf_opcode_media_streaming_mode, TRUE, "streaming"};
    Setting scans{wlan_intf_opcode_background_scan_enabled, FALSE, "background_scan"};

    std::optional<BOOL> Read(const Setting& setting) const noexcept {
        DWORD bytes{};
        void* data = nullptr;
        auto status = WlanQueryInterface(handle, &id, setting.opcode, nullptr, &bytes, &data, nullptr);
        std::unique_ptr<void, decltype(&WlanFreeMemory)> value(data, WlanFreeMemory);
        if (status == ERROR_SUCCESS && (!data || bytes < sizeof(BOOL))) status = ERROR_INVALID_DATA;
        if (status != ERROR_SUCCESS) {
            log.Write(setting.name, status);
            return {};
        }
        const BOOL state = *static_cast<const BOOL*>(data) != FALSE;
        log.Write(setting.name, NO_ERROR, state);
        return state;
    }

    void Save(Setting& setting) const noexcept {
        if (const auto value = Read(setting)) {
            setting.original = *value;
            setting.valid = true;
        }
    }

    void Apply(Setting& setting) const noexcept {
        if (!setting.valid || setting.original == setting.desired) return;
        const auto status = WlanSetInterface(handle, &id, setting.opcode, sizeof(BOOL), &setting.desired, nullptr);
        setting.changed = status == ERROR_SUCCESS;
        log.Write(setting.name, status, setting.desired);
    }

    void Restore(const Setting& setting) const noexcept {
        if (!setting.changed) return;
        BOOL original = setting.original;
        const auto status = WlanSetInterface(handle, &id, setting.opcode, sizeof(original), &original, nullptr);
        log.Write(setting.name, status, setting.original);
    }

    ~Radio() {
        if (!handle) return;
        log.Write("restore", NO_ERROR);
        Restore(scans);
        Restore(streaming);
        log.Write("after_restore", NO_ERROR);
        Read(streaming);
        Read(scans);
        log.Write("close", WlanCloseHandle(handle, nullptr));
    }
};

void Run(std::stop_token stop, WlanSession::Role role, const std::string& remote) {
    Log log(role);
    log.Write("connected", NO_ERROR);
    auto id = FindRadio(remote, log);
    if (!id || stop.stop_requested()) return;
    Radio radio{log, *id};
    DWORD version{};
    const auto status = WlanOpenHandle(2, nullptr, &version, &radio.handle);
    if (status != ERROR_SUCCESS) {
        radio.handle = nullptr;
        log.Write("open", status);
        return;
    }
    log.Write("original", NO_ERROR);
    radio.Save(radio.streaming);
    radio.Save(radio.scans);
    if (stop.stop_requested()) return;
    log.Write("apply", NO_ERROR);
    radio.Apply(radio.streaming);
    radio.Apply(radio.scans);
    log.Write("effective", NO_ERROR);
    radio.Read(radio.streaming);
    radio.Read(radio.scans);
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    wake.wait(lock, stop, [] { return false; });
}
}

void WlanSession::Start(rtc::PeerConnection& peer) noexcept {
    if (worker_.joinable()) return;
    wchar_t enabled[2]{};
    if (GetEnvironmentVariableW(L"EIDOLON_MANAGE_WLAN", enabled, 2) != 1 || enabled[0] != L'1') return;
    try {
        rtc::Candidate remote;
        if (!peer.getSelectedCandidatePair(nullptr, &remote) || !remote.address()) {
            Log(role_).Write("no_selected_peer", ERROR_NOT_FOUND);
            return;
        }
        worker_ = std::jthread([role = role_, address = *remote.address()](std::stop_token stop) {
            try {
                Run(stop, role, address);
            } catch (...) {
                Log(role).Write("worker_failed", ERROR_GEN_FAILURE);
            }
        });
    } catch (...) {
        Log(role_).Write("startup_failed", ERROR_GEN_FAILURE);
    }
}

void WlanSession::Stop() noexcept {
    worker_ = std::jthread{};
}
