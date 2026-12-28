#include "audio/wasapi_opus_capturer.h"
#include "audio/capture_loop.h"
#include "protocol.h"
#include <windows.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <algorithm>
#include <chrono>
#include <system_error>
#include <iostream>
#include <vector>

#pragma warning(push)
#pragma warning(disable: 4996)
extern "C" {
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
}
#pragma warning(pop)

#pragma comment(lib, "winmm.lib")

WasapiOpusCapturer::WasapiOpusCapturer() = default;

WasapiOpusCapturer::~WasapiOpusCapturer() noexcept {
    Shutdown();
}

ULONG STDMETHODCALLTYPE WasapiOpusCapturer::AddRef() {
    return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE WasapiOpusCapturer::Release() {
    return refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
}

HRESULT STDMETHODCALLTYPE WasapiOpusCapturer::QueryInterface(REFIID riid, void** ppvObject) {
    if (!ppvObject) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
        *ppvObject = static_cast<IMMNotificationClient*>(this);
        AddRef();
        return S_OK;
    }
    *ppvObject = nullptr;
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE WasapiOpusCapturer::OnDeviceStateChanged(LPCWSTR, DWORD) {
    return S_OK;
}

HRESULT STDMETHODCALLTYPE WasapiOpusCapturer::OnDeviceAdded(LPCWSTR) {
    return S_OK;
}

HRESULT STDMETHODCALLTYPE WasapiOpusCapturer::OnDeviceRemoved(LPCWSTR) {
    return S_OK;
}

HRESULT STDMETHODCALLTYPE WasapiOpusCapturer::OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) {
    if (flow == eRender && role == eConsole) {
        if (deviceChangedEvent_) {
            if (!SetEvent(deviceChangedEvent_)) {
                const DWORD error = GetLastError();
                notificationError_.store(error ? error : ERROR_GEN_FAILURE, std::memory_order_relaxed);
            }
        }
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE WasapiOpusCapturer::OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) {
    return S_OK;
}

bool WasapiOpusCapturer::InitializeCodecs() {
    int opusError = 0;
    opusEncoder_ = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &opusError);
    if (opusError != OPUS_OK || !opusEncoder_) {
        return false;
    }
    opus_encoder_ctl(opusEncoder_, OPUS_SET_BITRATE(160000));
    opus_encoder_ctl(opusEncoder_, OPUS_SET_COMPLEXITY(10));
    opus_encoder_ctl(opusEncoder_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
    return true;
}

bool WasapiOpusCapturer::InitializeDevice() {
    if (!deviceEnumerator_) return false;

    ComPtr<IMMDevice> device;
    HRESULT hr = deviceEnumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr)) {
        return false;
    }

    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &audioClient_);
    if (FAILED(hr)) {
        return false;
    }

    WAVEFORMATEX* mixFormat = nullptr;
    hr = audioClient_->GetMixFormat(&mixFormat);
    if (FAILED(hr)) {
        return false;
    }

    channels_ = mixFormat->nChannels;
    sampleRate_ = mixFormat->nSamplesPerSec;
    bitsPerSample_ = mixFormat->wBitsPerSample;
    if (mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mixFormat);
        isFloat_ = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    } else {
        isFloat_ = (mixFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
    }

    hr = audioClient_->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK,
        2000000,
        0,
        mixFormat,
        nullptr
    );
    CoTaskMemFree(mixFormat);
    if (FAILED(hr)) {
        return false;
    }

    hr = audioClient_->GetService(IID_PPV_ARGS(&captureClient_));
    if (FAILED(hr)) {
        return false;
    }

    AVSampleFormat inSampleFmt = AV_SAMPLE_FMT_FLT;
    if (!isFloat_) {
        if (bitsPerSample_ == 16) {
            inSampleFmt = AV_SAMPLE_FMT_S16;
        } else if (bitsPerSample_ == 32) {
            inSampleFmt = AV_SAMPLE_FMT_S32;
        }
    }

#if LIBAVUTIL_VERSION_MAJOR >= 57
    AVChannelLayout inLayout;
    av_channel_layout_default(&inLayout, static_cast<int>(channels_));
    AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
    int ret = swr_alloc_set_opts2(
        &swrCtx_,
        &outLayout,
        AV_SAMPLE_FMT_FLT,
        48000,
        &inLayout,
        inSampleFmt,
        static_cast<int>(sampleRate_),
        0,
        nullptr
    );
    av_channel_layout_uninit(&inLayout);
    if (ret < 0 || !swrCtx_) {
        return false;
    }
#else
    int64_t inLayout = av_get_default_channel_layout(static_cast<int>(channels_));
    int64_t outLayout = AV_CH_LAYOUT_STEREO;
    swrCtx_ = swr_alloc_set_opts(
        nullptr,
        outLayout,
        AV_SAMPLE_FMT_FLT,
        48000,
        inLayout,
        inSampleFmt,
        static_cast<int>(sampleRate_),
        0,
        nullptr
    );
    if (!swrCtx_) {
        return false;
    }
#endif

    if (swr_init(swrCtx_) < 0) {
        return false;
    }

    deviceStarted_ = SUCCEEDED(audioClient_->Start());
    return deviceStarted_;
}

void WasapiOpusCapturer::ShutdownDevice() noexcept {
    if (deviceStarted_) {
        audioClient_->Stop();
    }
    captureClient_.Reset();
    audioClient_.Reset();
    if (swrCtx_) {
        swr_free(&swrCtx_);
        swrCtx_ = nullptr;
    }
    deviceStarted_ = false;
}

bool WasapiOpusCapturer::Initialize() {
    Shutdown();
    deviceChangedEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!deviceChangedEvent_ || !InitializeCodecs()) {
        Shutdown();
        return false;
    }
    return true;
}

void WasapiOpusCapturer::Shutdown() noexcept {
    Stop();
    if (opusEncoder_) {
        opus_encoder_destroy(opusEncoder_);
        opusEncoder_ = nullptr;
    }
    if (deviceChangedEvent_) {
        CloseHandle(deviceChangedEvent_);
        deviceChangedEvent_ = nullptr;
    }
}

bool WasapiOpusCapturer::Start() {
    if (!opusEncoder_ || !deviceChangedEvent_) return false;
    if (running_.load()) return true;
    if (captureThread_.joinable()) captureThread_.join();
    running_.store(true);
    try {
        captureThread_ = std::thread([this] {
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (FAILED(hr)) {
                std::cerr << "[Host Audio] COM initialization failed: " << hr << '\n';
                running_.store(false);
                return;
            }
            const bool timerActive = timeBeginPeriod(1) == TIMERR_NOERROR;
            try {
                CaptureLoop();
            } catch (const std::exception& error) {
                std::cerr << "[Host Audio] Capture failed: " << error.what() << '\n';
            }
            ShutdownDevice();
            if (deviceEnumerator_) {
                deviceEnumerator_->UnregisterEndpointNotificationCallback(this);
                deviceEnumerator_.Reset();
            }
            if (timerActive) timeEndPeriod(1);
            CoUninitialize();
            running_.store(false);
        });
    } catch (const std::system_error& error) {
        running_.store(false);
        std::cerr << "[Host Audio] Cannot start worker: " << error.what() << '\n';
        return false;
    }
    return true;
}

void WasapiOpusCapturer::CaptureLoop() {
    constexpr int kOpusFrameSize = 960;
    constexpr size_t kOpusFrameFloats = static_cast<size_t>(kOpusFrameSize * 2);
    constexpr size_t kRingBufferCapacity = 48000 * 2;
    constexpr size_t kMaxResampleFloats = 8192 * 2;

    std::vector<float> ringBuffer(kRingBufferCapacity, 0.0f);
    size_t ringReadPos = 0;
    size_t ringAvailable = 0;
    std::vector<float> resampleOutBuffer(kMaxResampleFloats, 0.0f);
    std::vector<float> encodeFrameBuffer(kOpusFrameFloats, 0.0f);
    std::vector<uint8_t> opusPacket(ProtocolLimits::OPUS_PACKET_BYTES);

    auto wait = [&](std::chrono::milliseconds delay) {
        if (!running_) return AudioCapture::Wake::Stop;
        const DWORD result = WaitForSingleObject(deviceChangedEvent_, static_cast<DWORD>(delay.count()));
        if (!running_) return AudioCapture::Wake::Stop;
        if (result == WAIT_FAILED) {
            std::cerr << "[Host Audio] Device wait failed: " << GetLastError() << '\n';
            return AudioCapture::Wake::Stop;
        }
        const auto error = notificationError_.exchange(ERROR_SUCCESS, std::memory_order_relaxed);
        if (error != ERROR_SUCCESS) {
            std::cerr << "[Host Audio] Device notification failed: " << error << '\n';
            return AudioCapture::Wake::DeviceChanged;
        }
        return result == WAIT_OBJECT_0 ? AudioCapture::Wake::DeviceChanged : AudioCapture::Wake::Timeout;
    };

    auto open = [&] {
        if (!deviceEnumerator_) {
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        IID_PPV_ARGS(&deviceEnumerator_)))) return false;
            if (FAILED(deviceEnumerator_->RegisterEndpointNotificationCallback(this))) {
                deviceEnumerator_.Reset();
                return false;
            }
        }
        if (!InitializeDevice()) return false;
        ringReadPos = 0;
        ringAvailable = 0;
        opus_encoder_ctl(opusEncoder_, OPUS_RESET_STATE);
        std::cout << "[Host Audio] Capturing default output on thread " << GetCurrentThreadId() << '\n';
        return true;
    };

    auto read = [&] {
        UINT32 packetLength = 0;
        if (FAILED(captureClient_->GetNextPacketSize(&packetLength))) return AudioCapture::Packet::DeviceLost;
        if (!packetLength) return AudioCapture::Packet::Empty;

        BYTE* data = nullptr;
        UINT32 numFrames = 0;
        DWORD flags = 0;
        const HRESULT hr = captureClient_->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) return AudioCapture::Packet::Empty;
        if (FAILED(hr)) return AudioCapture::Packet::DeviceLost;

        int convertedSamples = 0;
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
            int64_t dstSamples = av_rescale_rnd(numFrames, 48000, sampleRate_, AV_ROUND_UP);
            convertedSamples = static_cast<int>(std::min<int64_t>(dstSamples, kMaxResampleFloats / 2));
            std::fill(resampleOutBuffer.begin(), resampleOutBuffer.begin() + (convertedSamples * 2), 0.0f);
        } else if (data && swrCtx_) {
            int maxOutSamples = swr_get_out_samples(swrCtx_, static_cast<int>(numFrames));
            if (maxOutSamples > 0 && static_cast<size_t>(maxOutSamples * 2) <= kMaxResampleFloats) {
                uint8_t* outData[1] = { reinterpret_cast<uint8_t*>(resampleOutBuffer.data()) };
                const uint8_t* inData[1] = { data };
                convertedSamples = swr_convert(
                    swrCtx_,
                    outData,
                    maxOutSamples,
                    inData,
                    static_cast<int>(numFrames)
                );
            }
        }

        if (FAILED(captureClient_->ReleaseBuffer(numFrames))) return AudioCapture::Packet::DeviceLost;

        if (convertedSamples > 0) {
            size_t convertedFloats = static_cast<size_t>(convertedSamples * 2);
            size_t writePos = (ringReadPos + ringAvailable) % kRingBufferCapacity;
            for (size_t i = 0; i < convertedFloats; ++i) {
                if (ringAvailable < kRingBufferCapacity) {
                    ringBuffer[writePos] = resampleOutBuffer[i];
                    writePos = (writePos + 1) % kRingBufferCapacity;
                    ringAvailable++;
                } else {
                    ringBuffer[ringReadPos] = resampleOutBuffer[i];
                    ringReadPos = (ringReadPos + 1) % kRingBufferCapacity;
                }
            }
        }

        while (ringAvailable >= kOpusFrameFloats) {
            for (size_t i = 0; i < kOpusFrameFloats; ++i) {
                encodeFrameBuffer[i] = ringBuffer[(ringReadPos + i) % kRingBufferCapacity];
            }
            ringReadPos = (ringReadPos + kOpusFrameFloats) % kRingBufferCapacity;
            ringAvailable -= kOpusFrameFloats;

            opus_int32 encodedBytes = opus_encode_float(
                opusEncoder_,
                encodeFrameBuffer.data(),
                kOpusFrameSize,
                opusPacket.data(),
                static_cast<opus_int32>(opusPacket.size())
            );
            if (encodedBytes > 0 && encodedAudioCallback_) {
                encodedAudioCallback_(opusPacket.data(), static_cast<size_t>(encodedBytes));
            }
        }

        return AudioCapture::Packet::Ready;
    };

    AudioCapture::Run(wait, open, read, [this] { ShutdownDevice(); });
}

void WasapiOpusCapturer::Stop() noexcept {
    if (running_.exchange(false) && deviceChangedEvent_ && !SetEvent(deviceChangedEvent_)) {
        std::cerr << "[Host Audio] Failed to wake capture thread: " << GetLastError() << '\n';
    }
    if (captureThread_.joinable()) captureThread_.join();
}
