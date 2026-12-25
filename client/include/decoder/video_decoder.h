#pragma once

#include <d3d11.h>
#include <cstdint>
#include <functional>
#include <span>

struct DecodedFrame {
    int64_t frameId{0};
    ID3D11Texture2D* texture{nullptr};
    uint32_t subresourceIndex{0};
    uint32_t width{0};
    uint32_t height{0};
};

enum class DecodeStatus {
    Accepted,
    Rejected,
    Failed
};

class IVideoDecoder {
public:
    virtual ~IVideoDecoder() noexcept = default;

    virtual bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context) = 0;
    virtual void Shutdown() noexcept = 0;

    virtual DecodeStatus Decode(std::span<const uint8_t> paddedFrame, int64_t frameId, bool render) = 0;
    virtual bool Flush() noexcept = 0;
    virtual void SetFrameCallback(std::function<void(const DecodedFrame&)> callback) = 0;
};
