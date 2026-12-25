#define SDL_MAIN_HANDLED
#include "audio/sdl_opus_player.h"

int main() {
    SDL_SetMainReady();
    if (SDL_setenv("SDL_AUDIODRIVER", "dummy", 1) != 0) return 1;
    SDLOpusPlayer player;
    if (!player.Initialize()) return 2;
    constexpr uint8_t silence[] = {0xf8, 0xff, 0xfe};
    for (int i = 0; i < 50; ++i) {
        SDLOpusPlayer::QueueSample sample;
        if (!player.DecodeAndPlay(silence, sizeof(silence), sample)) return 3;
        if (!sample.cleared) continue;
        if (sample.beforeMs != 120) return 4;
        if (!player.DecodeAndPlay(silence, sizeof(silence), sample)) return 5;
        // A 20 ms device tick may occur between the two calls.
        if (sample.beforeMs == 60 || sample.beforeMs == 40) return 0;
    }
    return 6;
}
