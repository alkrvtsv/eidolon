#include "audio/sdl_opus_player.h"
#include <chrono>
#include <iostream>

SDLOpusPlayer::SDLOpusPlayer() = default;

SDLOpusPlayer::~SDLOpusPlayer() noexcept {
    Shutdown();
}

bool SDLOpusPlayer::Initialize() {
    Shutdown();

    int error = OPUS_OK;
    decoder_ = opus_decoder_create(kSampleRate, kChannels, &error);
    if (error != OPUS_OK || !decoder_) {
        std::cerr << "[Client ERROR] Failed to create Opus decoder: " << error << std::endl;
        return false;
    }

    if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
        std::cerr << "[Client ERROR] SDL_InitSubSystem(AUDIO) failed: " << SDL_GetError() << std::endl;
        Shutdown();
        return false;
    }
    audioSubsystemReady_ = true;

    if (!TryOpenDevice()) {
        std::cerr << "[Client WARNING] No audio output device found, waiting for connection..." << std::endl;
    }

    return true;
}

void SDLOpusPlayer::RetryOutput(Clock::time_point now) {
    if (now >= retryAt_) TryOpenDevice();
}

SDL_AudioDeviceID SDLOpusPlayer::TryOpenDevice() {
    {
        std::lock_guard lock(playbackMutex_);
        if (deviceId_) return deviceId_;
    }
    if (!audioSubsystemReady_) {
        return 0;
    }

    SDL_AudioSpec desiredSpec = {};
    desiredSpec.freq = kSampleRate;
    desiredSpec.format = AUDIO_F32SYS;
    desiredSpec.channels = kChannels;
    desiredSpec.samples = 960;
    desiredSpec.callback = nullptr;

    SDL_AudioSpec obtainedSpec = {};
    SDL_AudioDeviceID newDeviceId = SDL_OpenAudioDevice(nullptr, 0, &desiredSpec, &obtainedSpec, 0);
    if (newDeviceId == 0) {
        // An output can become available without another SDL_AUDIODEVICEADDED.
        retryAt_ = Clock::now() + std::chrono::seconds(1);
        return 0;
    }

    retryAt_ = Clock::time_point::max();
    SDL_PauseAudioDevice(newDeviceId, 0);
    {
        std::lock_guard lock(playbackMutex_);
        deviceId_ = newDeviceId;
    }
    std::cout << "[Client] Audio device connected, playback started" << std::endl;
    return newDeviceId;
}

void SDLOpusPlayer::ResetStream() noexcept {
    std::lock_guard lock(playbackMutex_);
    if (deviceId_) SDL_ClearQueuedAudio(deviceId_);
    if (decoder_) opus_decoder_ctl(decoder_, OPUS_RESET_STATE);
    tail_.count = 0;
}

void SDLOpusPlayer::OnOutputRemoved(SDL_AudioDeviceID removed) {
    {
        std::lock_guard lock(playbackMutex_);
        if (!removed || removed != deviceId_) return;
        deviceId_ = 0;
        tail_.count = 0;
        if (decoder_) opus_decoder_ctl(decoder_, OPUS_RESET_STATE);
    }
    // Closing a backend can block. Audio callbacks see no device in the meantime.
    SDL_CloseAudioDevice(removed);
    if (!TryOpenDevice()) {
        std::cerr << "[Client] Waiting for an audio output device\n";
    }
}

void SDLOpusPlayer::Shutdown() noexcept {
    retryAt_ = Clock::time_point::max();
    SDL_AudioDeviceID dev;
    {
        std::lock_guard lock(playbackMutex_);
        dev = deviceId_;
        deviceId_ = 0;
        tail_.count = 0;
        if (decoder_) {
            opus_decoder_destroy(decoder_);
            decoder_ = nullptr;
        }
    }
    if (dev) SDL_CloseAudioDevice(dev);
    if (audioSubsystemReady_) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        audioSubsystemReady_ = false;
    }
}

bool SDLOpusPlayer::DecodeAndPlay(const uint8_t* data, size_t size) {
    QueueSample sample;
    return DecodeAndPlay(data, size, sample);
}

bool SDLOpusPlayer::DecodeAndPlay(const uint8_t* data, size_t size, QueueSample& sample) {
    sample = {};
    std::lock_guard lock(playbackMutex_);
    const SDL_AudioDeviceID dev = deviceId_;
    if (!decoder_ || dev == 0 || !data || size == 0) {
        return false;
    }

    int samplesDecoded = opus_decode_float(
        decoder_,
        data,
        static_cast<opus_int32>(size),
        pcmOutBuffer_,
        kMaxFrameSize,
        0
    );

    if (samplesDecoded <= 0) {
        return false;
    }

    uint32_t currentQueuedBytes = SDL_GetQueuedAudioSize(dev);
    sample.beforeMs = currentQueuedBytes * 1000.0 / (kSampleRate * kChannels * sizeof(float));
    if (currentQueuedBytes > kMaxLatencyBytes) {
        // The device may have consumed a block since the first query.
        SDL_LockAudioDevice(dev);
        const auto queued = SDL_GetQueuedAudioSize(dev);
        bool restored = true;
        if (queued > kMaxLatencyBytes) {
            sample.beforeMs = queued * 1000.0 / (kSampleRate * kChannels * sizeof(float));
            sample.cleared = true;
            SDL_ClearQueuedAudio(dev);
            restored = SDL_QueueAudio(dev, tail_.samples.data(),
                                      static_cast<Uint32>(tail_.count * sizeof(float))) == 0;
        }
        SDL_UnlockAudioDevice(dev);
        if (!restored) {
            tail_.count = 0;
            return false;
        }
    }

    uint32_t bytesToWrite = static_cast<uint32_t>(samplesDecoded * kChannels * sizeof(float));
    if (SDL_QueueAudio(dev, pcmOutBuffer_, bytesToWrite) == 0) {
        tail_.Append(pcmOutBuffer_, bytesToWrite / sizeof(float));
        return true;
    }

    static thread_local auto nextReport = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now >= nextReport) {
        std::cerr << "[Client SDL] Failed to queue audio: " << SDL_GetError() << '\n';
        nextReport = now + std::chrono::seconds(1);
    }
    return false;
}
