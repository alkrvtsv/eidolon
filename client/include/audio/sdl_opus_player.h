#pragma once

#include "audio/audio_player.h"
#include "audio/pcm_tail.h"
#include <SDL2/SDL.h>
#include <opus/opus.h>
#include <atomic>

class SDLOpusPlayer final : public IAudioPlayer {
public:
    SDLOpusPlayer();
    ~SDLOpusPlayer() noexcept override;

    bool Initialize() override;
    void Shutdown() noexcept override;
    bool DecodeAndPlay(const uint8_t* data, size_t size) override;
    struct QueueSample {
        double beforeMs{-1};
        bool cleared{false};
    };
    bool DecodeAndPlay(const uint8_t* data, size_t size, QueueSample& sample);
    bool TryOpenDevice();

private:
    static constexpr int kSampleRate = 48000;
    static constexpr int kChannels = 2;
    static constexpr int kMaxFrameSize = 5760;
    static constexpr uint32_t kMaxLatencyBytes = (kSampleRate * kChannels * sizeof(float) * 100) / 1000;

    PcmTail<kSampleRate * kChannels * 40 / 1000> tail_;
    OpusDecoder* decoder_{nullptr};
    std::atomic<SDL_AudioDeviceID> deviceId_{0};
    bool audioSubsystemReady_{false};
    float pcmOutBuffer_[kMaxFrameSize * kChannels]{};
};