#pragma once

#include "audio/audio_player.h"
#include "audio/pcm_tail.h"
#include <SDL2/SDL.h>
#include <opus/opus.h>
#include <chrono>
#include <mutex>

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
    SDL_AudioDeviceID TryOpenDevice();
    void RetryOutput(std::chrono::steady_clock::time_point now);
    void OnOutputRemoved(SDL_AudioDeviceID removed);
    void ResetStream() noexcept;

private:
    static constexpr int kSampleRate = 48000;
    static constexpr int kChannels = 2;
    static constexpr int kMaxFrameSize = 5760;
    static constexpr uint32_t kMaxLatencyBytes = (kSampleRate * kChannels * sizeof(float) * 100) / 1000;

    PcmTail<kSampleRate * kChannels * 40 / 1000> tail_;
    OpusDecoder* decoder_{nullptr};
    // Device lifecycle runs on the SDL thread, playback and reset on WebRTC threads.
    std::mutex playbackMutex_;
    SDL_AudioDeviceID deviceId_{0};
    bool audioSubsystemReady_{false};
    using Clock = std::chrono::steady_clock;
    Clock::time_point retryAt_{Clock::time_point::max()};
    float pcmOutBuffer_[kMaxFrameSize * kChannels]{};
};
