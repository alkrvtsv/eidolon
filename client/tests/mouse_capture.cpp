#define SDL_MAIN_HANDLED
#include "input/input_handler.h"
#include <vector>

int main() {
    std::vector<std::vector<uint8_t>> sent;
    InputHandler handler;
    handler.SetWindowSize(800, 600);
    handler.SetInputCallback([&](const uint8_t* data, size_t size) {
        sent.emplace_back(data, data + size);
    });
    handler.SetMouseCaptured(true);
    SDL_Event move{};
    move.type = SDL_MOUSEMOTION;
    move.motion.x = 100;
    move.motion.y = 200;
    handler.ProcessEvent(move);
    if (sent.size() != 1 || !ReadProtocolMessage<MouseAbsoluteMessage>(sent.front())) return 1;
    handler.SetMouseCaptured(false);
    sent.clear();
    move.motion.x = 400;
    move.motion.y = 300;
    handler.ProcessEvent(move);
    if (!sent.empty()) return 2;

    SDL_Event click{};
    click.type = SDL_MOUSEBUTTONDOWN;
    click.button.button = SDL_BUTTON_LEFT;
    click.button.x = 600;
    click.button.y = 150;
    handler.ProcessEvent(click);
    click.type = SDL_MOUSEBUTTONUP;
    handler.ProcessEvent(click);
    if (!handler.IsMouseCaptured()) return 3;
    if (sent.size() != 1) return 4;
    const auto position = ReadProtocolMessage<MouseAbsoluteMessage>(sent.front());
    if (!position || position->x != 49151 || position->y != 16383 || position->sequence != 1) return 5;

    sent.clear();
    click.type = SDL_MOUSEBUTTONDOWN;
    handler.ProcessEvent(click);
    click.type = SDL_MOUSEBUTTONUP;
    handler.ProcessEvent(click);
    if (sent.size() != 2) return 6;
    const auto down = ReadProtocolMessage<MouseButtonMessage>(sent.front());
    const auto up = ReadProtocolMessage<MouseButtonMessage>(sent.back());
    if (!down || !up || !down->pressed || up->pressed ||
        down->button != SDL_BUTTON_LEFT || up->button != SDL_BUTTON_LEFT) return 7;

    handler.SetMouseCaptured(false);
    CursorPositionMessage hidden;
    hidden.visible = 0;
    handler.UpdateCursorPosition(hidden);
    sent.clear();
    click.button.button = SDL_BUTTON_RIGHT;
    click.type = SDL_MOUSEBUTTONDOWN;
    handler.ProcessEvent(click);
    click.type = SDL_MOUSEBUTTONUP;
    handler.ProcessEvent(click);
    if (!handler.IsMouseCaptured() || !sent.empty()) return 8;
    move.motion.xrel = -4;
    handler.ProcessEvent(move);
    if (sent.size() != 1 || !ReadProtocolMessage<MouseRelativeMessage>(sent.front())) return 9;
    sent.clear();
    SDL_Event key{};
    key.type = SDL_KEYDOWN;
    key.key.keysym.scancode = SDL_SCANCODE_W;
    click.type = SDL_MOUSEBUTTONDOWN;
    handler.ProcessEvent(key);
    handler.ProcessEvent(click);
    if (sent.size() != 2) return 10;
    handler.ForgetPressedInputs();
    sent.clear();
    key.key.repeat = 1;
    handler.ProcessEvent(key);
    key.type = SDL_KEYUP;
    handler.ProcessEvent(key);
    click.type = SDL_MOUSEBUTTONUP;
    handler.ProcessEvent(click);
    if (!sent.empty()) return 11;
    key.key.repeat = 0;
    key.type = SDL_KEYDOWN;
    handler.ProcessEvent(key);
    handler.ReleaseAllKeys();
    if (sent.size() != 2) return 12;
    const auto released = ReadProtocolMessage<KeyboardMessage>(sent.back());
    if (!released || released->pressed || released->vkCode != 'W') return 13;
    return 0;
}
