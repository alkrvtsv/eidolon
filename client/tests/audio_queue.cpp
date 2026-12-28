#define SDL_MAIN_HANDLED
#include "audio/sdl_opus_player.h"
#include <chrono>

int main() {
    SDL_SetMainReady();
    if (SDL_setenv("SDL_AUDIODRIVER", "dummy", 1) != 0) return 1;
    constexpr uint8_t silence[] = {0xf8, 0xff, 0xfe};
    // The dummy backend allows one playback device. Free it without an SDL added event.
    {
        SDLOpusPlayer owner;
        SDLOpusPlayer waiting;
        const auto beforeOpen = std::chrono::steady_clock::now();
        if (!owner.Initialize() || !owner.TryOpenDevice() || !waiting.Initialize()) return 13;
        if (waiting.DecodeAndPlay(silence, sizeof(silence))) return 14;
        owner.Shutdown();
        const auto now = std::chrono::steady_clock::now();
        waiting.RetryOutput(beforeOpen + std::chrono::milliseconds(999));
        if (waiting.DecodeAndPlay(silence, sizeof(silence))) return 15;
        waiting.RetryOutput(now + std::chrono::seconds(1));
        if (!waiting.DecodeAndPlay(silence, sizeof(silence))) return 16;
    }
    SDLOpusPlayer player;
    if (!player.Initialize()) return 2;
    const auto output = player.TryOpenDevice();
    if (!output) return 7;
    SDL_PauseAudioDevice(output, 1);
    if (!player.DecodeAndPlay(silence, sizeof(silence)) || !SDL_GetQueuedAudioSize(output)) return 8;
    player.OnOutputRemoved(output + 1);
    if (!SDL_GetQueuedAudioSize(output)) return 9;
    player.ResetStream();
    if (SDL_GetQueuedAudioSize(output) != 0) return 10;
    if (!player.DecodeAndPlay(silence, sizeof(silence))) return 11;
    player.OnOutputRemoved(output);
    const auto replacement = player.TryOpenDevice();
    if (!replacement || SDL_GetQueuedAudioSize(replacement) != 0) return 12;
    // Pause the dummy backend to make the queue depth deterministic.
    SDL_PauseAudioDevice(replacement, 1);
    for (int i = 0; i < 50; ++i) {
        SDLOpusPlayer::QueueSample sample;
        if (!player.DecodeAndPlay(silence, sizeof(silence), sample)) return 3;
        if (!sample.cleared) continue;
        if (sample.beforeMs != 120) return 4;
        if (!player.DecodeAndPlay(silence, sizeof(silence), sample)) return 5;
        if (sample.beforeMs == 60) return 0;
    }
    return 6;
}
