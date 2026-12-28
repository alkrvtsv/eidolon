#pragma once

#include "encoder/video_encoder.h"
#include "nvEncodeAPI.h"
#include <d3d11.h>
#include <d3d11_4.h>
#include <windows.h>
#include <wrl/client.h>
#include <memory>
#include <array>
#include <atomic>

using Microsoft::WRL::ComPtr;

class NVENCEncoder final : public IVideoEncoder {
public:
    explicit NVENCEncoder(const std::atomic<bool>& stopRequested);
    ~NVENCEncoder() noexcept override;

    bool Initialize(ID3D11Device* device, const EncoderConfig& config) override;
    void Shutdown() noexcept override;

    EncodeResult EncodeFrame(ID3D11Texture2D* texture, bool forceIDR) override;
    ID3D11Texture2D* GetNextInputTexture() override;
    EncodeResult EncodeCurrentSlot(bool forceIDR) override;
    EncodeResult EncodeLastValidSlot(bool forceIDR) override;

    void SetBitrate(uint32_t bitrateBps) override;
    // Called between frames on the encoding thread. Supersedes any queued bitrate.
    bool TryReconfigureRates(const EncoderConfig& next);

    struct FrameTimings {
        double gpuWaitMs{0};
        double encodePictureMs{0};
        double lockBitstreamMs{0};
    };

    uint32_t ConfiguredBitrate() const noexcept { return currentBitrate_; }
    FrameTimings GetFrameTimings() const noexcept { return frameTimings_; }

    void SetEncodedFrameCallback(std::function<void(const uint8_t*, size_t)> callback) override {
        encodedCallback_ = std::move(callback);
    }

    uint32_t GetWidth() const override { return config_.width; }
    uint32_t GetHeight() const override { return config_.height; }

private:
    friend struct NvencRatesTest;
    static constexpr int kSlotCount = 3;

    struct ResourceSlot {
        ComPtr<ID3D11Texture2D> inputTexture;
        NV_ENC_REGISTERED_PTR registeredResource{nullptr};
        NV_ENC_INPUT_PTR mappedResource{nullptr};
        NV_ENC_OUTPUT_PTR bitstreamBuffer{nullptr};
        bool outputPending{false};
        bool outputLocked{false};
    };

    EncodeResult EncodeSlot(int slotIndex, bool forceIDR);
    bool LockOutput(ResourceSlot& slot, NV_ENC_LOCK_BITSTREAM& output) noexcept;
    bool ReleaseSlot(ResourceSlot& slot) noexcept;
    void DrainPendingCommands();
    void ApplyBitrateChange(uint32_t bitrateBps);
    bool InitializeGpuSync();
    HRESULT WaitForGpuCompletion();

    HMODULE nvencModule_{nullptr};
    std::unique_ptr<NV_ENCODE_API_FUNCTION_LIST> nvApi_;
    void* encoder_{nullptr};
    bool initialized_{false};
    bool failed_{false};
    const std::atomic<bool>& stopRequested_;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D11Fence> gpuFence_;
    uint64_t fenceValue_{0};
    HANDLE fenceEvent_{nullptr};

    EncoderConfig config_{};
    NV_ENC_INITIALIZE_PARAMS initParams_{};
    NV_ENC_CONFIG encodeConfig_{};
    uint64_t frameIndex_{0};
    FrameTimings frameTimings_{};

    std::array<ResourceSlot, kSlotCount> slots_{};
    int currentSlot_{0};
    int lastValidSlot_{-1};

    uint32_t currentBitrate_{0};
    uint32_t pendingBitrate_{0};
    std::function<void(const uint8_t*, size_t)> encodedCallback_;
};
