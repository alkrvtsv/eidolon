#include "input/windows_input_injector.h"
#include <chrono>
#include <iostream>
#include <limits>

namespace {

bool SubmitInput(INPUT& input) {
    SetLastError(ERROR_SUCCESS);
    if (SendInput(1, &input, sizeof(input)) == 1) return true;
    const DWORD error = GetLastError();
    static thread_local auto nextReport = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now >= nextReport) {
        std::cerr << "[Host Input] SendInput rejected the event. Win32 error: " << error << '\n';
        nextReport = now + std::chrono::seconds(1);
    }
    return false;
}

}

WindowsInputInjector::WindowsInputInjector() = default;

WindowsInputInjector::~WindowsInputInjector() noexcept {
    ReleaseAll();
}

bool WindowsInputInjector::Initialize() {
    return true;
}

void WindowsInputInjector::InjectMouseRelative(int32_t deltaX, int32_t deltaY) {
    INPUT input = {};
    input.type = INPUT_MOUSE;
    input.mi.dx = deltaX;
    input.mi.dy = deltaY;
    input.mi.dwFlags = MOUSEEVENTF_MOVE;
    SubmitInput(input);
}

void WindowsInputInjector::InjectMouseAbsolute(uint16_t x, uint16_t y) {
    INPUT input = {};
    input.type = INPUT_MOUSE;
    input.mi.dx = static_cast<LONG>(x);
    input.mi.dy = static_cast<LONG>(y);
    input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    SubmitInput(input);
}

void WindowsInputInjector::InjectMouseButton(uint8_t button, bool pressed) {
    INPUT input = {};
    input.type = INPUT_MOUSE;

    switch (button) {
    case 1:
        input.mi.dwFlags = pressed ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        break;
    case 2:
        input.mi.dwFlags = pressed ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
        break;
    case 3:
        input.mi.dwFlags = pressed ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
        break;
    case 4:
        input.mi.dwFlags = pressed ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        input.mi.mouseData = XBUTTON1;
        break;
    case 5:
        input.mi.dwFlags = pressed ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        input.mi.mouseData = XBUTTON2;
        break;
    default:
        return;
    }

    if (SubmitInput(input)) {
        pressedMouseButtons_[button] = pressed;
    }
}

void WindowsInputInjector::InjectMouseWheel(int32_t deltaX, int32_t deltaY) {
    constexpr int32_t MIN_WHEEL_STEPS = (std::numeric_limits<int32_t>::min)() / WHEEL_DELTA;
    constexpr int32_t MAX_WHEEL_STEPS = (std::numeric_limits<int32_t>::max)() / WHEEL_DELTA;
    if (deltaX < MIN_WHEEL_STEPS || deltaX > MAX_WHEEL_STEPS ||
        deltaY < MIN_WHEEL_STEPS || deltaY > MAX_WHEEL_STEPS) return;

    if (deltaY != 0) {
        INPUT input = {};
        input.type = INPUT_MOUSE;
        input.mi.dwFlags = MOUSEEVENTF_WHEEL;
        input.mi.mouseData = static_cast<DWORD>(deltaY * WHEEL_DELTA);
        SubmitInput(input);
    }
    if (deltaX != 0) {
        INPUT input = {};
        input.type = INPUT_MOUSE;
        input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        input.mi.mouseData = static_cast<DWORD>(deltaX * WHEEL_DELTA);
        SubmitInput(input);
    }
}

void WindowsInputInjector::InjectKeyboard(uint16_t vkCode, bool pressed) {
    if (vkCode == 0 || vkCode >= pressedKeys_.size()) return;

    INPUT input = {};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vkCode;
    input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vkCode, MAPVK_VK_TO_VSC));
    input.ki.dwFlags = pressed ? 0 : KEYEVENTF_KEYUP;

    if ((vkCode >= VK_PRIOR && vkCode <= VK_DOWN) ||
        vkCode == VK_INSERT || vkCode == VK_DELETE ||
        vkCode == VK_LWIN || vkCode == VK_RWIN ||
        vkCode == VK_RMENU || vkCode == VK_RCONTROL ||
        vkCode == VK_DIVIDE || vkCode == VK_NUMLOCK) {
        input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }

    if (SubmitInput(input)) {
        pressedKeys_[vkCode] = pressed;
    }
}

void WindowsInputInjector::ReleaseAll() noexcept {
    for (std::size_t key = 0; key < pressedKeys_.size(); ++key) {
        if (pressedKeys_[key]) InjectKeyboard(static_cast<uint16_t>(key), false);
    }

    for (std::size_t button = 0; button < pressedMouseButtons_.size(); ++button) {
        if (pressedMouseButtons_[button]) InjectMouseButton(static_cast<uint8_t>(button), false);
    }
}
