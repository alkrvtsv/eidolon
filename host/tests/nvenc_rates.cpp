#include "encoder/nvenc_encoder.h"

// Use the real NVENC wrapper with a fake driver. No GPU or capture session is needed.
struct NvencRatesTest {
    std::atomic<bool> stop{false};
    NVENCEncoder encoder{stop};
    unsigned calls{};
    bool reject{};
    uint32_t fps{}, bitrate{}, vbv{};

    static NVENCSTATUS NVENCAPI Reconfigure(void* handle, NV_ENC_RECONFIGURE_PARAMS* request) {
        auto& self = *static_cast<NvencRatesTest*>(handle);
        ++self.calls;
        const auto& init = request->reInitEncodeParams;
        if (!init.encodeConfig || init.encodeConfig == &self.encoder.encodeConfig_ ||
            init.encodeWidth != 1920 || init.encodeHeight != 1080 ||
            init.frameRateDen != 1 || init.encodeConfig->gopLength != NVENC_INFINITE_GOPLENGTH ||
            request->resetEncoder || request->forceIDR) return NV_ENC_ERR_INVALID_PARAM;
        self.fps = init.frameRateNum;
        self.bitrate = init.encodeConfig->rcParams.averageBitRate;
        self.vbv = init.encodeConfig->rcParams.vbvBufferSize;
        return self.reject ? NV_ENC_ERR_INVALID_PARAM : NV_ENC_SUCCESS;
    }

    ~NvencRatesTest() {
        // The fake handle has no underlying session to destroy.
        encoder.encoder_ = nullptr;
    }

    int Run() {
        encoder.nvApi_ = std::make_unique<NV_ENCODE_API_FUNCTION_LIST>();
        encoder.nvApi_->nvEncReconfigureEncoder = Reconfigure;
        encoder.encoder_ = this;
        encoder.initialized_ = true;
        encoder.initParams_.encodeConfig = &encoder.encodeConfig_;
        encoder.initParams_.encodeWidth = 1920;
        encoder.initParams_.encodeHeight = 1080;
        encoder.initParams_.frameRateNum = 60;
        encoder.initParams_.frameRateDen = 1;
        encoder.encodeConfig_.gopLength = NVENC_INFINITE_GOPLENGTH;
        encoder.lastValidSlot_ = 2;
        encoder.SetBitrate(20'000'000);
        EncoderConfig next;
        next.frameRateNum = 120;
        next.bitRate = 36'000'000;
        next.vbvBufferSize = 450'000;
        next.maxBitRate = 45'000'000;
        if (!encoder.TryReconfigureRates(next)) return 1;
        encoder.DrainPendingCommands();
        if (calls != 1 || fps != 120 || bitrate != next.bitRate || vbv != next.vbvBufferSize ||
            encoder.lastValidSlot_ != 2 || encoder.initParams_.encodeConfig != &encoder.encodeConfig_) return 2;

        encoder.SetBitrate(30'000'000);
        encoder.DrainPendingCommands();
        if (calls != 2 || fps != 120 || bitrate != 30'000'000 || vbv != 500'000) return 3;
        next.frameRateNum = 60;
        next.vbvBufferSize = 900'000;
        reject = true;
        if (encoder.TryReconfigureRates(next) || calls != 3 || encoder.ConfiguredBitrate() != 30'000'000 ||
            encoder.initParams_.frameRateNum != 120 || encoder.config_.frameRateNum != 120 ||
            encoder.encodeConfig_.rcParams.vbvBufferSize != 500'000) return 4;
        reject = false;
        if (!encoder.TryReconfigureRates(next) || fps != 60 || vbv != 900'000) return 5;
        next.width = 1280;
        if (encoder.TryReconfigureRates(next) || calls != 4) return 6;
        return 0;
    }
};

int main() {
    return NvencRatesTest{}.Run();
}
