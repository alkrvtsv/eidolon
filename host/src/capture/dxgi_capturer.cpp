#include "capture/dxgi_capturer.h"
#include <iostream>

namespace {

CaptureStatus CaptureFailure(const char* operation, HRESULT hr) {
    std::cerr << "[Host DXGI] " << operation << " failed: " << hr << '\n';
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_SESSION_DISCONNECTED) {
        return CaptureStatus::AccessLost;
    }
    return CaptureStatus::Error;
}

}

DXGICapturer::DXGICapturer() {
    shapeBuffer_.resize(64 * 64 * 4);
    convertedShapeBuffer_.resize(64 * 64 * 4);
}

DXGICapturer::~DXGICapturer() noexcept {
    Shutdown();
}

HRESULT DXGICapturer::Initialize() {
    Shutdown();

    D3D_FEATURE_LEVEL featureLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL featureLevel;

    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        featureLevels, ARRAYSIZE(featureLevels),
        D3D11_SDK_VERSION, &device_, &featureLevel, &context_
    );

    if (FAILED(hr)) return hr;

    ComPtr<IDXGIDevice> dxgiDevice;
    hr = device_.As(&dxgiDevice);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIAdapter> dxgiAdapter;
    hr = dxgiDevice->GetAdapter(&dxgiAdapter);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIOutput> dxgiOutput;
    hr = dxgiAdapter->EnumOutputs(0, &dxgiOutput);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIOutput1> dxgiOutput1;
    hr = dxgiOutput.As(&dxgiOutput1);
    if (FAILED(hr)) return hr;

    DXGI_OUTPUT_DESC outDesc = {};
    hr = dxgiOutput->GetDesc(&outDesc);
    if (FAILED(hr)) return hr;
    if (outDesc.DesktopCoordinates.right <= outDesc.DesktopCoordinates.left ||
        outDesc.DesktopCoordinates.bottom <= outDesc.DesktopCoordinates.top) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    width_ = outDesc.DesktopCoordinates.right - outDesc.DesktopCoordinates.left;
    height_ = outDesc.DesktopCoordinates.bottom - outDesc.DesktopCoordinates.top;

    return dxgiOutput1->DuplicateOutput(device_.Get(), &duplication_);
}

void DXGICapturer::Shutdown() noexcept {
    ReleaseFrame();
    duplication_.Reset();
    context_.Reset();
    device_.Reset();
    width_ = 0;
    height_ = 0;
}

void DXGICapturer::ResendCursorState() {
    if (hasCachedShape_ && cursorShapeCallback_ && !cachedShapeData_.empty()) {
        cursorShapeCallback_(cachedShape_, cachedShapeData_.data());
    }
    if (hasCachedPos_ && cursorPositionCallback_) {
        cursorPositionCallback_(cachedPos_);
    }
}

CaptureStatus DXGICapturer::AcquireFrame(ID3D11Texture2D** outTexture, uint32_t timeoutMs) {
    if (!outTexture) return CaptureFailure("AcquireFrame", E_POINTER);
    *outTexture = nullptr;
    if (!duplication_) return CaptureFailure("AcquireFrame", E_UNEXPECTED);

    if (const auto status = ReleaseFrame(); status != CaptureStatus::Success) {
        return status;
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
    ComPtr<IDXGIResource> desktopResource;

    HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &frameInfo, &desktopResource);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        ProcessCursor(frameInfo);
        return CaptureStatus::Timeout;
    }

    if (FAILED(hr)) {
        return CaptureFailure("AcquireNextFrame", hr);
    }

    frameAcquired_ = true;
    hr = desktopResource ? desktopResource.As(&currentFrameTexture_) : E_UNEXPECTED;
    if (FAILED(hr)) {
        const auto textureStatus = CaptureFailure("Query desktop frame texture", hr);
        const auto status = ReleaseFrame();
        return status == CaptureStatus::Success ? textureStatus : status;
    }

    ProcessCursor(frameInfo);

    *outTexture = currentFrameTexture_.Get();
    (*outTexture)->AddRef();
    return CaptureStatus::Success;
}

CaptureStatus DXGICapturer::ReleaseFrame() noexcept {
    if (!frameAcquired_) {
        return CaptureStatus::Success;
    }
    frameAcquired_ = false;
    currentFrameTexture_.Reset();
    const HRESULT hr = duplication_ ? duplication_->ReleaseFrame() : E_UNEXPECTED;
    return FAILED(hr) ? CaptureFailure("ReleaseFrame", hr) : CaptureStatus::Success;
}

void DXGICapturer::ProcessCursor(const DXGI_OUTDUPL_FRAME_INFO& frameInfo) {
    CURSORINFO ci = { sizeof(CURSORINFO) };
    bool isShowing = true;
    if (GetCursorInfo(&ci)) {
        isShowing = (ci.flags & CURSOR_SHOWING) != 0;
    }

    if (frameInfo.LastMouseUpdateTime.QuadPart != 0 || isShowing != (cachedPos_.visible != 0)) {
        cachedPos_.type = MessageType::CursorPosition;
        if (frameInfo.PointerPosition.Visible) {
            cachedPos_.x = frameInfo.PointerPosition.Position.x;
            cachedPos_.y = frameInfo.PointerPosition.Position.y;
        } else if (ci.flags & CURSOR_SHOWING) {
            cachedPos_.x = ci.ptScreenPos.x;
            cachedPos_.y = ci.ptScreenPos.y;
        }
        cachedPos_.visible = isShowing ? 1 : 0;
        hasCachedPos_ = true;

        if (cursorPositionCallback_) {
            cursorPositionCallback_(cachedPos_);
        }
    }

    if (frameInfo.PointerShapeBufferSize > 0) {
        if (shapeBuffer_.size() < frameInfo.PointerShapeBufferSize) {
            shapeBuffer_.resize(frameInfo.PointerShapeBufferSize);
        }

        UINT requiredSize = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo = {};
        HRESULT hr = duplication_->GetFramePointerShape(
            frameInfo.PointerShapeBufferSize,
            shapeBuffer_.data(),
            &requiredSize,
            &shapeInfo
        );

        if (SUCCEEDED(hr) && shapeInfo.Width > 0 && shapeInfo.Height > 0 && shapeInfo.Width <= 256 && shapeInfo.Height <= 256) {
            CursorShapeMessage msg = {};
            msg.type = MessageType::CursorShape;
            msg.width = shapeInfo.Width;
            msg.height = shapeInfo.Height;
            msg.hotspotX = shapeInfo.HotSpot.x;
            msg.hotspotY = shapeInfo.HotSpot.y;

            if (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
                size_t expectedSize = static_cast<size_t>(shapeInfo.Width) * shapeInfo.Height * 4;
                if (requiredSize >= expectedSize && shapeBuffer_.size() >= expectedSize) {
                    msg.dataSize = static_cast<uint32_t>(expectedSize);
                    cachedShape_ = msg;
                    cachedShapeData_.assign(shapeBuffer_.data(), shapeBuffer_.data() + expectedSize);
                    hasCachedShape_ = true;

                    if (cursorShapeCallback_) {
                        cursorShapeCallback_(msg, shapeBuffer_.data());
                    }
                }
            } else if (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
                UINT actualHeight = shapeInfo.Height / 2;
                if (actualHeight > 0) {
                    msg.height = actualHeight;
                    size_t rgbaSize = static_cast<size_t>(shapeInfo.Width) * actualHeight * 4;
                    msg.dataSize = static_cast<uint32_t>(rgbaSize);

                    if (convertedShapeBuffer_.size() < rgbaSize) {
                        convertedShapeBuffer_.resize(rgbaSize);
                    }

                    auto* dst = reinterpret_cast<uint32_t*>(convertedShapeBuffer_.data());
                    const uint8_t* andMask = shapeBuffer_.data();
                    const uint8_t* xorMask = shapeBuffer_.data() + (shapeInfo.Pitch * actualHeight);

                    size_t totalNeeded = static_cast<size_t>(shapeInfo.Pitch) * shapeInfo.Height;
                    if (requiredSize >= totalNeeded && shapeBuffer_.size() >= totalNeeded) {
                        bool hasXor = false;
                        for (UINT row = 0; row < actualHeight; ++row) {
                            for (UINT col = 0; col < shapeInfo.Width; ++col) {
                                UINT byteIdx = (row * shapeInfo.Pitch) + (col / 8);
                                UINT bitMask = 0x80 >> (col % 8);

                                bool andBit = (andMask[byteIdx] & bitMask) != 0;
                                bool xorBit = (xorMask[byteIdx] & bitMask) != 0;

                                if (!andBit && !xorBit) {
                                    dst[row * shapeInfo.Width + col] = 0xFF000000;
                                } else if (!andBit && xorBit) {
                                    dst[row * shapeInfo.Width + col] = 0xFFFFFFFF;
                                } else if (andBit && xorBit) {
                                    dst[row * shapeInfo.Width + col] = 0xFFFFFFFF;
                                    hasXor = true;
                                } else {
                                    dst[row * shapeInfo.Width + col] = 0x00000000;
                                }
                            }
                        }

                        if (hasXor) {
                            for (UINT row = 0; row < actualHeight; ++row) {
                                for (UINT col = 0; col < shapeInfo.Width; ++col) {
                                    UINT byteIdx = (row * shapeInfo.Pitch) + (col / 8);
                                    UINT bitMask = 0x80 >> (col % 8);
                                    bool andBit = (andMask[byteIdx] & bitMask) != 0;
                                    bool xorBit = (xorMask[byteIdx] & bitMask) != 0;

                                    if (andBit && !xorBit) {
                                        bool neighborIsXor = false;
                                        for (int dr = -1; dr <= 1 && !neighborIsXor; ++dr) {
                                            for (int dc = -1; dc <= 1 && !neighborIsXor; ++dc) {
                                                if (dr == 0 && dc == 0) continue;
                                                int nr = static_cast<int>(row) + dr;
                                                int nc = static_cast<int>(col) + dc;
                                                if (nr >= 0 && nr < static_cast<int>(actualHeight) &&
                                                    nc >= 0 && nc < static_cast<int>(shapeInfo.Width)) {
                                                    UINT nByteIdx = (static_cast<UINT>(nr) * shapeInfo.Pitch) + (static_cast<UINT>(nc) / 8);
                                                    UINT nBitMask = 0x80 >> (static_cast<UINT>(nc) % 8);
                                                    if ((andMask[nByteIdx] & nBitMask) && (xorMask[nByteIdx] & nBitMask)) {
                                                        neighborIsXor = true;
                                                    }
                                                }
                                            }
                                        }
                                        if (neighborIsXor) {
                                            dst[row * shapeInfo.Width + col] = 0xFF000000;
                                        }
                                    }
                                }
                            }
                        }

                        cachedShape_ = msg;
                        cachedShapeData_.assign(convertedShapeBuffer_.data(), convertedShapeBuffer_.data() + rgbaSize);
                        hasCachedShape_ = true;

                        if (cursorShapeCallback_) {
                            cursorShapeCallback_(msg, convertedShapeBuffer_.data());
                        }
                    }
                }
            } else if (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                size_t expectedSize = static_cast<size_t>(shapeInfo.Width) * shapeInfo.Height * 4;
                if (requiredSize >= expectedSize && shapeBuffer_.size() >= expectedSize) {
                    msg.dataSize = static_cast<uint32_t>(expectedSize);
                    if (convertedShapeBuffer_.size() < expectedSize) {
                        convertedShapeBuffer_.resize(expectedSize);
                    }
                    auto* src = reinterpret_cast<const uint32_t*>(shapeBuffer_.data());
                    auto* dst = reinterpret_cast<uint32_t*>(convertedShapeBuffer_.data());
                    for (size_t i = 0; i < static_cast<size_t>(shapeInfo.Width) * shapeInfo.Height; ++i) {
                        uint32_t pixel = src[i];
                        uint32_t alpha = (pixel >> 24) & 0xFF;
                        if (alpha == 0) {
                            dst[i] = pixel | 0xFF000000;
                        } else if ((pixel & 0x00FFFFFF) != 0) {
                            dst[i] = 0xFFFFFFFF;
                        } else {
                            dst[i] = 0x00000000;
                        }
                    }
                    cachedShape_ = msg;
                    cachedShapeData_.assign(convertedShapeBuffer_.data(), convertedShapeBuffer_.data() + expectedSize);
                    hasCachedShape_ = true;

                    if (cursorShapeCallback_) {
                        cursorShapeCallback_(msg, convertedShapeBuffer_.data());
                    }
                }
            }
        }
    }
}
