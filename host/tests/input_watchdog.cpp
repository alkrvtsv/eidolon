#include "input/input_watchdog.h"
#include "input/windows_input_injector.h"
#include <vector>

namespace {
std::vector<INPUT> events;

bool RecordInput(INPUT& input) {
    events.push_back(input);
    return true;
}
}

int main() {
    using namespace std::chrono_literals;
    WindowsInputInjector injector(RecordInput);
    InputWatchdog watchdog;
    InputWatchdog::Time now{};
    if (!watchdog.AllowsInput(now) || watchdog.Deadline()) return 1;
    watchdog.Heartbeat(now);
    injector.InjectKeyboard('W', true);
    injector.InjectKeyboard(VK_LSHIFT, true);
    injector.InjectMouseButton(1, true);
    injector.InjectMouseButton(5, true);
    if (events.size() != 4) return 2;
    events.clear();

    // Holding controls with no further input must not trigger a reset.
    for (int i = 0; i < 40; ++i) {
        now += 250ms;
        if (watchdog.Expire(now) || !watchdog.AllowsInput(now)) return 3;
        watchdog.Heartbeat(now);
    }
    if (watchdog.Expire(now + 999ms) || !watchdog.AllowsInput(now + 999ms)) return 4;
    now += 1s;
    if (watchdog.AllowsInput(now) || !watchdog.Expire(now)) return 5;
    injector.ReleaseAll();
    if (watchdog.Expire(now + 1s) || watchdog.AllowsInput(now + 1s)) return 6;
    injector.ReleaseAll();
    if (events.size() != 4) return 7;
    if (events[0].ki.wVk != 'W' || events[1].ki.wVk != VK_LSHIFT ||
        !(events[0].ki.dwFlags & KEYEVENTF_KEYUP) || !(events[1].ki.dwFlags & KEYEVENTF_KEYUP)) return 8;
    if (events[2].mi.dwFlags != MOUSEEVENTF_LEFTUP || events[3].mi.dwFlags != MOUSEEVENTF_XUP ||
        events[3].mi.mouseData != XBUTTON2) return 9;
    watchdog.Heartbeat(now + 2s);
    if (!watchdog.AllowsInput(now + 2s)) return 10;
    return 0;
}
