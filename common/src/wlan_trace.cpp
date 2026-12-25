#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <vector>
#include <wlanapi.h>
#include "performance_log.h"
#include "wlan_trace.h"
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>

namespace {
using Clock = WlanTrace::Clock;

constexpr const char* EventName(DWORD code) noexcept {
    switch (code) {
        case wlan_notification_acm_scan_complete: return "scan_complete";
        case wlan_notification_acm_scan_fail: return "scan_fail";
        case wlan_notification_acm_scan_list_refresh: return "scan_list_refresh";
        case wlan_notification_acm_background_scan_enabled: return "background_scan_enabled";
        case wlan_notification_acm_background_scan_disabled: return "background_scan_disabled";
        case wlan_notification_acm_connection_start: return "connection_start";
        case wlan_notification_acm_connection_complete: return "connection_complete";
        case wlan_notification_acm_connection_attempt_fail: return "connection_failed";
        case wlan_notification_acm_disconnecting: return "disconnecting";
        case wlan_notification_acm_disconnected: return "disconnected";
        case wlan_notification_acm_interface_arrival: return "interface_arrival";
        case wlan_notification_acm_interface_removal: return "interface_removal";
        case wlan_notification_acm_power_setting_change: return "power_change";
        default: return nullptr;
    }
}

struct Event {
    Clock::time_point at;
    const char* name;
    unsigned adapter;
};

struct Monitor {
    HANDLE handle{};
    std::mutex mutex;
    std::array<GUID, 16> adapters{};
    unsigned adapterCount{};
    std::array<Event, 256> pending{};
    size_t count{};
    unsigned dropped{};

    // Local ordinals only. Never persist GUIDs or notification payloads.
    unsigned Adapter(const GUID& id) noexcept {
        for (unsigned i = 0; i < adapterCount; ++i) {
            if (IsEqualGUID(adapters[i], id)) return i + 1;
        }
        if (adapterCount == adapters.size()) return 0;
        adapters[adapterCount] = id;
        return ++adapterCount;
    }

    static void WINAPI Notify(PWLAN_NOTIFICATION_DATA data, PVOID context) noexcept {
        if (!data || data->NotificationSource != WLAN_NOTIFICATION_SOURCE_ACM) return;
        const auto name = EventName(data->NotificationCode);
        if (!name) return;
        const auto at = Clock::now();
        auto& self = *static_cast<Monitor*>(context);
        std::lock_guard lock(self.mutex);
        if (self.count == self.pending.size()) {
            ++self.dropped;
            return;
        }
        self.pending[self.count++] = {at, name, self.Adapter(data->InterfaceGuid)};
    }

    void Close() noexcept {
        if (!handle) return;
        // Never hold the callback mutex during unregistration or close.
        WlanRegisterNotification(handle, WLAN_NOTIFICATION_SOURCE_NONE, FALSE,
                                 nullptr, nullptr, nullptr, nullptr);
        WlanCloseHandle(handle, nullptr);
        handle = nullptr;
    }
    ~Monitor() { Close(); }
};

struct InterfaceSample {
    NET_LUID luid{};
    unsigned adapter{};
    ULONG64 received{};
    ULONG64 sent{};
    ULONG64 errors{};
    ULONG64 discarded{};
};

std::vector<InterfaceSample> ActiveWifi(Monitor& monitor, DWORD& status) {
    std::vector<InterfaceSample> result;
    MIB_IF_TABLE2* raw{};
    status = GetIfTable2(&raw);
    if (status != NO_ERROR) return result;
    std::unique_ptr<MIB_IF_TABLE2, decltype(&FreeMibTable)> table(raw, FreeMibTable);
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const auto& row = table->Table[i];
        if (row.Type != IF_TYPE_IEEE80211 || row.OperStatus != IfOperStatusUp ||
            row.InterfaceAndOperStatusFlags.FilterInterface) continue;
        result.push_back({row.InterfaceLuid, monitor.Adapter(row.InterfaceGuid), row.InOctets, row.OutOctets,
                          row.InErrors + row.OutErrors, row.InDiscards + row.OutDiscards});
    }
    return result;
}

void Record(std::stop_token stop, const std::string& base, Clock::time_point origin) {
    std::ofstream out;
    const auto path = OpenPerformanceLog(out, ("wlan_" + base).c_str());
    if (path.empty()) {
        std::fprintf(stderr, "[WLAN] Cannot create passive trace\n");
        return;
    }
    std::fprintf(stderr, "[WLAN] Passive trace: %s\n", path.c_str());
    out << "elapsed_us,event,adapter,status,value\n";
    auto write = [&](const char* name, unsigned id, DWORD status, long value = -1,
                     Clock::time_point at = Clock::now()) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(at - origin).count();
        out << us << ',' << name << ',' << id << ',' << status << ',' << value << '\n';
    };
    Monitor monitor;
    DWORD version{};
    DWORD statsStatus{};
    auto interfaces = ActiveWifi(monitor, statsStatus);
    write("active_wifi", 0, statsStatus, static_cast<long>(interfaces.size()));
    HANDLE handle{};
    auto status = WlanOpenHandle(2, nullptr, &version, &handle);
    write("open", 0, status);
    if (status == ERROR_SUCCESS) {
        monitor.handle = handle;

        PWLAN_INTERFACE_INFO_LIST raw{};
        status = WlanEnumInterfaces(handle, nullptr, &raw);
        std::unique_ptr<WLAN_INTERFACE_INFO_LIST, decltype(&WlanFreeMemory)> list(raw, WlanFreeMemory);
        write("interfaces", 0, status, raw ? static_cast<long>(raw->dwNumberOfItems) : -1);
        if (status == ERROR_SUCCESS && raw) {
            for (DWORD i = 0; i < raw->dwNumberOfItems; ++i) {
                const auto& info = raw->InterfaceInfo[i];
                const unsigned id = monitor.Adapter(info.InterfaceGuid);
                write("state", id, 0, static_cast<long>(info.isState));
                DWORD bytes{};
                void* data{};
                const auto result = WlanQueryInterface(handle, &info.InterfaceGuid,
                    wlan_intf_opcode_background_scan_enabled, nullptr, &bytes, &data, nullptr);
                std::unique_ptr<void, decltype(&WlanFreeMemory)> owner(data, WlanFreeMemory);
                const long enabled = result == ERROR_SUCCESS && data && bytes >= sizeof(BOOL)
                    ? (*static_cast<const BOOL*>(data) != FALSE ? 1L : 0L) : -1L;
                write("background_scan", id, result, enabled);
            }
        }

        status = WlanRegisterNotification(handle, WLAN_NOTIFICATION_SOURCE_ACM, FALSE,
                                          Monitor::Notify, &monitor, nullptr, nullptr);
        write("subscribe", 0, status);
    }
    if (status != ERROR_SUCCESS) {
        std::fprintf(stderr, "[WLAN] Scan notifications unavailable (Windows error %lu). "
                             "Missing scan events are inconclusive.\n", status);
    }
    out.flush();
    if (status != ERROR_SUCCESS && interfaces.empty()) return;
    std::condition_variable_any wake;
    for (;;) {
        std::array<Event, 256> batch;
        std::unique_lock lock(monitor.mutex);
        wake.wait_for(lock, stop, std::chrono::milliseconds(250), [] { return false; });
        const bool done = stop.stop_requested() || !out;
        if (done) {
            lock.unlock();
            monitor.Close();
            lock.lock();
        }
        const auto count = monitor.count;
        std::copy_n(monitor.pending.begin(), count, batch.begin());
        monitor.count = 0;
        lock.unlock();
        for (size_t i = 0; i < count; ++i) {
            write(batch[i].name, batch[i].adapter, 0, -1, batch[i].at);
        }
        if (done) {
            write("stop", 0, 0, static_cast<long>(monitor.dropped));
            break;
        }
        for (auto& sample : interfaces) {
            MIB_IF_ROW2 row{};
            row.InterfaceLuid = sample.luid;
            const auto code = GetIfEntry2(&row);
            if (code != NO_ERROR) {
                write("stats_failed", sample.adapter, code);
                continue;
            }
            const auto at = Clock::now();
            auto delta = [&](const char* name, ULONG64 current, ULONG64& last) {
                const auto us = std::chrono::duration_cast<std::chrono::microseconds>(at - origin).count();
                out << us << ',' << name << ',' << sample.adapter << ',';
                if (current < last) out << ERROR_INVALID_DATA << ",-1\n";
                else out << "0," << (current - last) << '\n';
                last = current;
            };
            delta("rx_bytes", row.InOctets, sample.received);
            delta("tx_bytes", row.OutOctets, sample.sent);
            delta("errors", row.InErrors + row.OutErrors, sample.errors);
            delta("discards", row.InDiscards + row.OutDiscards, sample.discarded);
        }
        if (count) out.flush();
    }
}
}

void WlanTrace::Start(const std::string& performancePath, Clock::time_point origin) noexcept {
    try {
        Stop();
        worker_ = std::jthread([base = performancePath.substr(0, performancePath.size() - 4), origin]
                               (std::stop_token stop) {
            try { Record(stop, base, origin); }
            catch (...) { std::fprintf(stderr, "[WLAN] Passive trace stopped\n"); }
        });
    } catch (...) {
        std::fprintf(stderr, "[WLAN] Cannot start passive trace\n");
    }
}

void WlanTrace::Stop() noexcept {
    worker_ = std::jthread{};
}
