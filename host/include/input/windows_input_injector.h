#pragma once

#include "input/input_injector.h"
#include <windows.h>
#include <bitset>

class WindowsInputInjector final : public IInputInjector {
public:
    WindowsInputInjector();
    explicit WindowsInputInjector(bool (&submit)(INPUT&)) : submit_(submit) {}
    ~WindowsInputInjector() noexcept override;

    bool Initialize() override;
    void InjectMouseRelative(int32_t deltaX, int32_t deltaY) override;
    void InjectMouseAbsolute(uint16_t x, uint16_t y) override;
    void InjectMouseButton(uint8_t button, bool pressed) override;
    void InjectMouseWheel(int32_t deltaX, int32_t deltaY) override;
    void InjectKeyboard(uint16_t vkCode, bool pressed) override;
    void ReleaseAll() noexcept;

private:
    bool (&submit_)(INPUT&);
    std::bitset<256> pressedKeys_;
    std::bitset<6> pressedMouseButtons_;
};
