#include "encoder/nvenc_encoder.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <utility>

namespace {

bool CheckNvencStatus(const char* operation, NVENCSTATUS status) {
    if (status == NV_ENC_SUCCESS) {
        return true;
    }
    std::cerr << "[NVENC ERROR] " << operation << " failed: " << status << '\n';
    return false;
}

}

NVENCEncoder::NVENCEncoder(const std::atomic<bool>& stopRequested) : stopRequested_(stopRequested) {}

NVENCEncoder::~NVENCEncoder() noexcept {
    Shutdown();
}

bool NVENCEncoder::InitializeGpuSync() {
    HRESULT hr = context_.As(&context4_);
    if (FAILED(hr)) {
        std::cerr << "[NVENC ERROR] ID3D11DeviceContext4 not available (requires Windows 10 1703+)" << std::endl;
        return false;
    }
    ComPtr<ID3D11Device5> device5;
    hr = device_.As(&device5);
    if (FAILED(hr)) {
        std::cerr << "[NVENC ERROR] ID3D11Device5 not available (requires Windows 10 1703+)" << std::endl;
        return false;
    }
    hr = device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpuFence_));
    if (FAILED(hr)) {
        std::cerr << "[NVENC ERROR] CreateFence failed: " << hr << std::endl;
        return false;
    }
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvent_) {
        std::cerr << "[NVENC ERROR] CreateEventW failed" << std::endl;
        return false;
    }
    fenceValue_ = 0;
    return true;
}

HRESULT NVENCEncoder::WaitForGpuCompletion() {
    constexpr auto WAIT_SLICE = std::chrono::milliseconds(50);
    constexpr auto FENCE_TIMEOUT = std::chrono::seconds(2);
    constexpr HRESULT CANCELLED = HRESULT_FROM_WIN32(ERROR_CANCELLED);

    if (stopRequested_.load(std::memory_order_relaxed)) {
        return CANCELLED;
    }
    if (!context4_ || !gpuFence_ || !fenceEvent_) {
        return E_UNEXPECTED;
    }
    const auto value = ++fenceValue_;
    HRESULT hr = context4_->Signal(gpuFence_.Get(), value);
    if (FAILED(hr)) {
        std::cerr << "[NVENC ERROR] D3D11 Signal failed: " << hr << '\n';
        return hr;
    }
    hr = gpuFence_->SetEventOnCompletion(value, fenceEvent_);
    if (FAILED(hr)) {
        std::cerr << "[NVENC ERROR] SetEventOnCompletion failed: " << hr << '\n';
        return hr;
    }

    const auto deadline = std::chrono::steady_clock::now() + FENCE_TIMEOUT;
    while (!stopRequested_.load(std::memory_order_relaxed)) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining <= std::chrono::milliseconds::zero()) {
            std::cerr << "[NVENC ERROR] GPU fence timed out\n";
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }

        const DWORD wait = WaitForSingleObject(fenceEvent_, static_cast<DWORD>((std::min)(remaining, WAIT_SLICE).count()));
        if (stopRequested_.load(std::memory_order_relaxed)) {
            return CANCELLED;
        }
        if (wait != WAIT_OBJECT_0 && wait != WAIT_TIMEOUT) {
            const auto error = wait == WAIT_FAILED ? GetLastError() : ERROR_GEN_FAILURE;
            std::cerr << "[NVENC ERROR] GPU fence wait failed: " << error << '\n';
            return HRESULT_FROM_WIN32(error ? error : ERROR_GEN_FAILURE);
        }
        hr = device_->GetDeviceRemovedReason();
        if (FAILED(hr) || wait == WAIT_OBJECT_0) {
            return hr;
        }
    }
    return CANCELLED;
}

bool NVENCEncoder::Initialize(ID3D11Device* device, const EncoderConfig& config) {
    if (!device) {
        return false;
    }

    Shutdown();
    if (encoder_) {
        return false;
    }
    device_ = device;
    device_->GetImmediateContext(&context_);

    if (!InitializeGpuSync()) {
        Shutdown();
        return false;
    }

    config_ = config;
    currentSlot_ = 0;
    lastValidSlot_ = -1;

    nvencModule_ = LoadLibraryW(L"nvEncodeAPI64.dll");
    if (!nvencModule_) {
        std::cerr << "[NVENC ERROR] LoadLibraryW failed: " << GetLastError() << '\n';
        Shutdown();
        return false;
    }

    typedef NVENCSTATUS(NVENCAPI* PNVENCODEAPICREATEINSTANCE)(NV_ENCODE_API_FUNCTION_LIST*);
    auto NvEncodeAPICreateInstance = reinterpret_cast<PNVENCODEAPICREATEINSTANCE>(
        GetProcAddress(nvencModule_, "NvEncodeAPICreateInstance")
    );

    if (!NvEncodeAPICreateInstance) {
        std::cerr << "[NVENC ERROR] GetProcAddress failed: " << GetLastError() << '\n';
        Shutdown();
        return false;
    }

    nvApi_ = std::make_unique<NV_ENCODE_API_FUNCTION_LIST>();
    nvApi_->version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (!CheckNvencStatus("NvEncodeAPICreateInstance", NvEncodeAPICreateInstance(nvApi_.get()))) {
        Shutdown();
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openSessionParams = {};
    openSessionParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openSessionParams.device = device_.Get();
    openSessionParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openSessionParams.apiVersion = NVENCAPI_VERSION;

    if (!CheckNvencStatus("nvEncOpenEncodeSessionEx", nvApi_->nvEncOpenEncodeSessionEx(&openSessionParams, &encoder_))) {
        Shutdown();
        return false;
    }

    NV_ENC_PRESET_CONFIG presetConfig = {};
    presetConfig.version = NV_ENC_PRESET_CONFIG_VER;
    presetConfig.presetCfg.version = NV_ENC_CONFIG_VER;

    GUID codecGuid = NV_ENC_CODEC_HEVC_GUID;
    GUID presetGuid = NV_ENC_PRESET_P3_GUID;

    if (!CheckNvencStatus("nvEncGetEncodePresetConfigEx",
                          nvApi_->nvEncGetEncodePresetConfigEx(encoder_, codecGuid, presetGuid,
                                                              NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &presetConfig))) {
        Shutdown();
        return false;
    }

    encodeConfig_ = presetConfig.presetCfg;
    encodeConfig_.gopLength = NVENC_INFINITE_GOPLENGTH;
    encodeConfig_.frameIntervalP = 1;
    encodeConfig_.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    encodeConfig_.rcParams.averageBitRate = config_.bitRate;
    encodeConfig_.rcParams.maxBitRate = config_.maxBitRate;
    encodeConfig_.rcParams.vbvBufferSize = config_.vbvBufferSize;
    encodeConfig_.rcParams.vbvInitialDelay = config_.vbvBufferSize;
    encodeConfig_.rcParams.enableLookahead = 0;
    encodeConfig_.rcParams.enableExtLookahead = 0;
    encodeConfig_.rcParams.lookaheadDepth = 0;
    encodeConfig_.rcParams.zeroReorderDelay = 1;

    encodeConfig_.encodeCodecConfig.hevcConfig.enableIntraRefresh = config_.enableIntraRefresh ? 1u : 0u;
    if (config_.enableIntraRefresh) {
        encodeConfig_.encodeCodecConfig.hevcConfig.intraRefreshPeriod = config_.intraRefreshPeriod;
        encodeConfig_.encodeCodecConfig.hevcConfig.intraRefreshCnt = config_.intraRefreshDuration;
    }

    encodeConfig_.encodeCodecConfig.hevcConfig.repeatSPSPPS = 1;
    encodeConfig_.encodeCodecConfig.hevcConfig.idrPeriod = NVENC_INFINITE_GOPLENGTH;
    encodeConfig_.encodeCodecConfig.hevcConfig.sliceMode = 0;
    encodeConfig_.encodeCodecConfig.hevcConfig.sliceModeData = 0;

    encodeConfig_.encodeCodecConfig.hevcConfig.hevcVUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    encodeConfig_.encodeCodecConfig.hevcConfig.hevcVUIParameters.colourDescriptionPresentFlag = 1;
    encodeConfig_.encodeCodecConfig.hevcConfig.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    encodeConfig_.encodeCodecConfig.hevcConfig.hevcVUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    encodeConfig_.encodeCodecConfig.hevcConfig.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    encodeConfig_.encodeCodecConfig.hevcConfig.hevcVUIParameters.videoFullRangeFlag = 1;

    initParams_.version = NV_ENC_INITIALIZE_PARAMS_VER;
    initParams_.encodeGUID = codecGuid;
    initParams_.presetGUID = presetGuid;
    initParams_.encodeWidth = config_.width;
    initParams_.encodeHeight = config_.height;
    initParams_.darWidth = config_.width;
    initParams_.darHeight = config_.height;
    initParams_.frameRateNum = config_.frameRateNum;
    initParams_.frameRateDen = config_.frameRateDen;
    initParams_.enablePTD = 1;
    initParams_.encodeConfig = &encodeConfig_;
    initParams_.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    if (!CheckNvencStatus("nvEncInitializeEncoder", nvApi_->nvEncInitializeEncoder(encoder_, &initParams_))) {
        Shutdown();
        return false;
    }
    initialized_ = true;

    currentBitrate_ = config_.bitRate;
    pendingBitrate_ = 0;

    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width = config_.width;
    texDesc.Height = config_.height;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_NV12;
    texDesc.SampleDesc.Count = 1;
    texDesc.SampleDesc.Quality = 0;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    texDesc.CPUAccessFlags = 0;
    texDesc.MiscFlags = 0;

    for (int i = 0; i < kSlotCount; ++i) {
        HRESULT hr = device_->CreateTexture2D(&texDesc, nullptr, &slots_[i].inputTexture);
        if (FAILED(hr)) {
            std::cerr << "[NVENC ERROR] CreateTexture2D failed: " << hr << '\n';
            Shutdown();
            return false;
        }

        NV_ENC_REGISTER_RESOURCE registerResource = {};
        registerResource.version = NV_ENC_REGISTER_RESOURCE_VER;
        registerResource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        registerResource.resourceToRegister = slots_[i].inputTexture.Get();
        registerResource.width = config_.width;
        registerResource.height = config_.height;
        registerResource.pitch = config_.width;
        registerResource.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;

        if (!CheckNvencStatus("nvEncRegisterResource", nvApi_->nvEncRegisterResource(encoder_, &registerResource))) {
            Shutdown();
            return false;
        }
        slots_[i].registeredResource = registerResource.registeredResource;

        NV_ENC_CREATE_BITSTREAM_BUFFER createBitstream = {};
        createBitstream.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        if (!CheckNvencStatus("nvEncCreateBitstreamBuffer", nvApi_->nvEncCreateBitstreamBuffer(encoder_, &createBitstream))) {
            Shutdown();
            return false;
        }
        slots_[i].bitstreamBuffer = createBitstream.bitstreamBuffer;
    }

    return true;
}

void NVENCEncoder::Shutdown() noexcept {
    if (nvApi_ && encoder_) {
        if (initialized_) {
            NV_ENC_PIC_PARAMS endOfStream = {};
            endOfStream.version = NV_ENC_PIC_PARAMS_VER;
            endOfStream.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
            if (CheckNvencStatus("nvEncEncodePicture(EOS)", nvApi_->nvEncEncodePicture(encoder_, &endOfStream))) {
                initialized_ = false;
            }
        }

        for (auto& slot : slots_) {
            if (slot.outputPending && !initialized_) {
                NV_ENC_LOCK_BITSTREAM discarded = {};
                LockOutput(slot, discarded);
            }
            if (!ReleaseSlot(slot)) {
                continue;
            }
            if (slot.registeredResource &&
                CheckNvencStatus("nvEncUnregisterResource", nvApi_->nvEncUnregisterResource(encoder_, slot.registeredResource))) {
                slot.registeredResource = nullptr;
            }
            if (slot.bitstreamBuffer &&
                CheckNvencStatus("nvEncDestroyBitstreamBuffer", nvApi_->nvEncDestroyBitstreamBuffer(encoder_, slot.bitstreamBuffer))) {
                slot.bitstreamBuffer = nullptr;
            }
        }
        if (!CheckNvencStatus("nvEncDestroyEncoder", nvApi_->nvEncDestroyEncoder(encoder_))) {
            failed_ = true;
            return;
        }
        encoder_ = nullptr;
    }
    for (auto& slot : slots_) {
        slot = {};
    }
    nvApi_.reset();
    initialized_ = false;
    failed_ = false;

    if (nvencModule_) {
        FreeLibrary(nvencModule_);
        nvencModule_ = nullptr;
    }

    gpuFence_.Reset();
    context4_.Reset();
    context_.Reset();
    device_.Reset();
    if (fenceEvent_) {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
    fenceValue_ = 0;
    lastValidSlot_ = -1;
    currentSlot_ = 0;
    currentBitrate_ = 0;
    pendingBitrate_ = 0;
}

ID3D11Texture2D* NVENCEncoder::GetNextInputTexture() {
    return failed_ ? nullptr : slots_[currentSlot_].inputTexture.Get();
}

void NVENCEncoder::SetBitrate(uint32_t bitrateBps) {
    if (bitrateBps == 0) {
        return;
    }
    pendingBitrate_ = bitrateBps;
}

void NVENCEncoder::DrainPendingCommands() {
    if (const auto bitrate = std::exchange(pendingBitrate_, 0); bitrate != 0) {
        ApplyBitrateChange(bitrate);
    }
}

void NVENCEncoder::ApplyBitrateChange(uint32_t bitrateBps) {
    if (bitrateBps == currentBitrate_ || !config_.frameRateDen) return;
    const auto fps = config_.frameRateNum / config_.frameRateDen;
    if (!fps) return;
    auto next = config_;
    next.bitRate = next.maxBitRate = bitrateBps;
    next.vbvBufferSize = (bitrateBps / fps) * 2;
    if (TryReconfigureRates(next)) {
        std::cout << "[NVENC] Dynamically reconfigured Bitrate to: " << (bitrateBps / 1000) << " kbps" << std::endl;
    }
}

bool NVENCEncoder::TryReconfigureRates(const EncoderConfig& next) {
    if (!initialized_ || failed_ || !encoder_ || !nvApi_ || !nvApi_->nvEncReconfigureEncoder ||
        !next.frameRateNum || !next.frameRateDen || !next.bitRate ||
        next.width != config_.width || next.height != config_.height) return false;

    auto updated = encodeConfig_;
    updated.rcParams.averageBitRate = next.bitRate;
    updated.rcParams.maxBitRate = next.maxBitRate;
    updated.rcParams.vbvBufferSize = next.vbvBufferSize;
    updated.rcParams.vbvInitialDelay = next.vbvBufferSize;
    NV_ENC_RECONFIGURE_PARAMS request{};
    request.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    request.reInitEncodeParams = initParams_;
    request.reInitEncodeParams.frameRateNum = next.frameRateNum;
    request.reInitEncodeParams.frameRateDen = next.frameRateDen;
    request.reInitEncodeParams.encodeConfig = &updated;
    if (!CheckNvencStatus("nvEncReconfigureEncoder", nvApi_->nvEncReconfigureEncoder(encoder_, &request))) {
        return false;
    }

    // Keep initParams_.encodeConfig pointing at the session-owned storage.
    encodeConfig_ = updated;
    initParams_.frameRateNum = config_.frameRateNum = next.frameRateNum;
    initParams_.frameRateDen = config_.frameRateDen = next.frameRateDen;
    currentBitrate_ = config_.bitRate = next.bitRate;
    config_.maxBitRate = next.maxBitRate;
    config_.vbvBufferSize = next.vbvBufferSize;
    pendingBitrate_ = 0;
    return true;
}

bool NVENCEncoder::LockOutput(ResourceSlot& slot, NV_ENC_LOCK_BITSTREAM& output) noexcept {
    output.version = NV_ENC_LOCK_BITSTREAM_VER;
    output.outputBitstream = slot.bitstreamBuffer;
    if (!CheckNvencStatus("nvEncLockBitstream", nvApi_->nvEncLockBitstream(encoder_, &output))) {
        return false;
    }
    slot.outputPending = false;
    slot.outputLocked = true;
    return true;
}

bool NVENCEncoder::ReleaseSlot(ResourceSlot& slot) noexcept {
    if (slot.outputPending) {
        return false;
    }
    if (slot.outputLocked) {
        if (!CheckNvencStatus("nvEncUnlockBitstream", nvApi_->nvEncUnlockBitstream(encoder_, slot.bitstreamBuffer))) {
            return false;
        }
        slot.outputLocked = false;
    }
    if (slot.mappedResource) {
        if (!CheckNvencStatus("nvEncUnmapInputResource", nvApi_->nvEncUnmapInputResource(encoder_, slot.mappedResource))) {
            return false;
        }
        slot.mappedResource = nullptr;
    }
    return true;
}

EncodeResult NVENCEncoder::EncodeSlot(int slotIndex, bool forceIDR) {
    if (!initialized_ || failed_ || slotIndex < 0 || slotIndex >= kSlotCount) {
        return {EncodeStatus::Fatal};
    }

    if (stopRequested_.load(std::memory_order_relaxed)) {
        return {EncodeStatus::Stopped};
    }
    DrainPendingCommands();

    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::duration<double, std::milli>;
    const auto waitStart = Clock::now();
    const HRESULT fenceStatus = WaitForGpuCompletion();
    frameTimings_.gpuWaitMs = Milliseconds(Clock::now() - waitStart).count();
    if (fenceStatus == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        failed_ = true;
        return {EncodeStatus::Stopped};
    }
    if (FAILED(fenceStatus)) {
        std::cerr << "[NVENC ERROR] GPU input synchronization failed: " << fenceStatus << '\n';
        failed_ = true;
        return {EncodeStatus::Fatal};
    }

    auto& slot = slots_[slotIndex];

    NV_ENC_MAP_INPUT_RESOURCE mapInput = {};
    mapInput.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mapInput.registeredResource = slot.registeredResource;

    const auto mapStatus = nvApi_->nvEncMapInputResource(encoder_, &mapInput);
    if (mapStatus == NV_ENC_ERR_ENCODER_BUSY) {
        return {EncodeStatus::Retry};
    }
    if (!CheckNvencStatus("nvEncMapInputResource", mapStatus)) {
        failed_ = true;
        return {EncodeStatus::Fatal};
    }
    if (!mapInput.mappedResource) {
        std::cerr << "[NVENC ERROR] nvEncMapInputResource returned no input handle\n";
        failed_ = true;
        return {EncodeStatus::Fatal};
    }
    slot.mappedResource = mapInput.mappedResource;

    NV_ENC_PIC_PARAMS picParams = {};
    picParams.version = NV_ENC_PIC_PARAMS_VER;
    picParams.inputBuffer = slot.mappedResource;
    picParams.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
    picParams.inputWidth = config_.width;
    picParams.inputHeight = config_.height;
    picParams.outputBitstream = slot.bitstreamBuffer;
    picParams.inputTimeStamp = frameIndex_;
    picParams.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;

    if (forceIDR) {
        picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    const auto encodeStart = Clock::now();
    const auto status = nvApi_->nvEncEncodePicture(encoder_, &picParams);
    frameTimings_.encodePictureMs = Milliseconds(Clock::now() - encodeStart).count();
    if (status == NV_ENC_SUCCESS || status == NV_ENC_ERR_NEED_MORE_INPUT) {
        ++frameIndex_;
        slot.outputPending = true;
    }
    if (status != NV_ENC_SUCCESS) {
        const bool released = ReleaseSlot(slot);
        if (status == NV_ENC_ERR_ENCODER_BUSY && released) {
            return {EncodeStatus::Retry};
        }
        CheckNvencStatus("nvEncEncodePicture", status);
        failed_ = true;
        return {EncodeStatus::Fatal};
    }

    NV_ENC_LOCK_BITSTREAM lockBitstream = {};
    const auto lockStart = Clock::now();
    if (!LockOutput(slot, lockBitstream)) {
        failed_ = true;
        return {EncodeStatus::Fatal};
    }

    frameTimings_.lockBitstreamMs = Milliseconds(Clock::now() - lockStart).count();
    const bool hasOutput = lockBitstream.bitstreamBufferPtr && lockBitstream.bitstreamSizeInBytes > 0;
    const bool isIdr = lockBitstream.pictureType == NV_ENC_PIC_TYPE_IDR;
    try {
        if (hasOutput && encodedCallback_) {
            encodedCallback_(reinterpret_cast<const uint8_t*>(lockBitstream.bitstreamBufferPtr), lockBitstream.bitstreamSizeInBytes);
        }
    } catch (...) {
        failed_ = !ReleaseSlot(slot);
        throw;
    }

    if (!ReleaseSlot(slot)) {
        failed_ = true;
        return {EncodeStatus::Fatal};
    }
    if (!hasOutput) {
        std::cerr << "[NVENC ERROR] nvEncLockBitstream returned no data\n";
        return {EncodeStatus::Retry};
    }
    return {EncodeStatus::FrameReady, isIdr};
}

EncodeResult NVENCEncoder::EncodeCurrentSlot(bool forceIDR) {
    const auto result = EncodeSlot(currentSlot_, forceIDR);
    if (result.status == EncodeStatus::FrameReady) {
        lastValidSlot_ = currentSlot_;
        currentSlot_ = (currentSlot_ + 1) % kSlotCount;
    }
    return result;
}

EncodeResult NVENCEncoder::EncodeLastValidSlot(bool forceIDR) {
    if (failed_) {
        return {EncodeStatus::Fatal};
    }
    if (lastValidSlot_ < 0) {
        return {EncodeStatus::Retry};
    }
    return EncodeSlot(lastValidSlot_, forceIDR);
}

EncodeResult NVENCEncoder::EncodeFrame(ID3D11Texture2D* texture, bool forceIDR) {
    auto* target = GetNextInputTexture();
    if (!initialized_ || !texture || !target || !context_) {
        return {EncodeStatus::Fatal};
    }

    context_->CopyResource(target, texture);

    return EncodeCurrentSlot(forceIDR);
}
