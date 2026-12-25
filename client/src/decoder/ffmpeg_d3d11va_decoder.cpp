#include "decoder/ffmpeg_d3d11va_decoder.h"
#include <algorithm>
#include <limits>
#include <iostream>
#include <memory>

namespace {

AVCodecParserContext* CreateFrameParser(AVCodecID codecId) noexcept {
    auto* parser = av_parser_init(codecId);
    if (parser) parser->flags |= PARSER_FLAG_COMPLETE_FRAMES;
    return parser;
}

void LogAvError(const char* operation, int error) {
    char details[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(error, details, sizeof(details));
    std::cerr << "[Client FFmpeg] " << operation << " failed: " << details << " (" << error << ")\n";
}

}

FFmpegD3D11VADecoder::FFmpegD3D11VADecoder() = default;

FFmpegD3D11VADecoder::~FFmpegD3D11VADecoder() noexcept {
    Shutdown();
}

AVPixelFormat FFmpegD3D11VADecoder::GetHwFormat(AVCodecContext* /*ctx*/, const AVPixelFormat* pix_fmts) {
    while (*pix_fmts != AV_PIX_FMT_NONE) {
        if (*pix_fmts == AV_PIX_FMT_D3D11) {
            return AV_PIX_FMT_D3D11;
        }
        pix_fmts++;
    }
    return AV_PIX_FMT_NONE;
}

bool FFmpegD3D11VADecoder::InitializeHardwareContext() {
    hwDeviceCtx_ = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!hwDeviceCtx_) {
        return false;
    }

    auto* hwctx = reinterpret_cast<AVHWDeviceContext*>(hwDeviceCtx_->data);
    auto* d3d11ctx = reinterpret_cast<AVD3D11VADeviceContext*>(hwctx->hwctx);

    device_->AddRef();
    d3d11ctx->device = device_.Get();
    d3d11ctx->lock = nullptr;
    d3d11ctx->unlock = nullptr;

    if (const int status = av_hwdevice_ctx_init(hwDeviceCtx_); status < 0) {
        LogAvError("av_hwdevice_ctx_init", status);
        av_buffer_unref(&hwDeviceCtx_);
        return false;
    }

    return true;
}

bool FFmpegD3D11VADecoder::Initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!device || !context) {
        return false;
    }

    Shutdown();

    av_log_set_level(AV_LOG_WARNING);

    device_ = device;
    context_ = context;

    codec_ = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    if (!codec_) {
        Shutdown();
        return false;
    }

    parserContext_ = CreateFrameParser(codec_->id);
    if (!parserContext_) {
        Shutdown();
        return false;
    }

    codecContext_ = avcodec_alloc_context3(codec_);
    if (!codecContext_) {
        Shutdown();
        return false;
    }

    if (!InitializeHardwareContext()) {
        Shutdown();
        return false;
    }

    codecContext_->hw_device_ctx = av_buffer_ref(hwDeviceCtx_);
    if (!codecContext_->hw_device_ctx) {
        LogAvError("av_buffer_ref", AVERROR(ENOMEM));
        Shutdown();
        return false;
    }
    codecContext_->get_format = GetHwFormat;
    codecContext_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    codecContext_->flags2 |= AV_CODEC_FLAG2_FAST;
    codecContext_->thread_count = 1;

    if (const int status = avcodec_open2(codecContext_, codec_, nullptr); status < 0) {
        LogAvError("avcodec_open2", status);
        Shutdown();
        return false;
    }

    packet_ = av_packet_alloc();
    frame_ = av_frame_alloc();

    if (!packet_ || !frame_) {
        Shutdown();
        return false;
    }

    return true;
}

bool FFmpegD3D11VADecoder::Flush() noexcept {
    if (!codecContext_ || !codec_ || !parserContext_) {
        return false;
    }
    auto* parser = CreateFrameParser(codec_->id);
    if (!parser) {
        std::cerr << "[Client FFmpeg] Failed to recreate HEVC parser\n";
        return false;
    }
    avcodec_flush_buffers(codecContext_);
    av_parser_close(parserContext_);
    parserContext_ = parser;
    return true;
}

void FFmpegD3D11VADecoder::Shutdown() noexcept {
    if (frame_) {
        av_frame_free(&frame_);
        frame_ = nullptr;
    }

    if (packet_) {
        av_packet_free(&packet_);
        packet_ = nullptr;
    }

    if (codecContext_) {
        avcodec_free_context(&codecContext_);
        codecContext_ = nullptr;
    }

    if (parserContext_) {
        av_parser_close(parserContext_);
        parserContext_ = nullptr;
    }

    if (hwDeviceCtx_) {
        av_buffer_unref(&hwDeviceCtx_);
        hwDeviceCtx_ = nullptr;
    }

    codec_ = nullptr;
    context_.Reset();
    device_.Reset();
}

DecodeStatus FFmpegD3D11VADecoder::ReportDecodeError(const char* operation, int error) {
    if (error == AVERROR_INVALIDDATA) {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastRejectedFrameLog_ >= std::chrono::seconds(1)) {
            LogAvError(operation, error);
            lastRejectedFrameLog_ = now;
        }
        return DecodeStatus::Rejected;
    }
    LogAvError(operation, error);
    return DecodeStatus::Failed;
}

int FFmpegD3D11VADecoder::ReceiveFrames(bool render) {
    for (;;) {
        const int status = avcodec_receive_frame(codecContext_, frame_);
        if (status < 0) return status;

        if (frame_->format != AV_PIX_FMT_D3D11 || !frame_->data[0] || frame_->width <= 0 || frame_->height <= 0) {
            av_frame_unref(frame_);
            return AVERROR(EINVAL);
        }

        if (render && frameCallback_) {
            DecodedFrame decodedFrame;
            decodedFrame.frameId = frame_->pts;
            decodedFrame.texture = reinterpret_cast<ID3D11Texture2D*>(frame_->data[0]);
            decodedFrame.subresourceIndex = static_cast<uint32_t>(reinterpret_cast<intptr_t>(frame_->data[1]));
            decodedFrame.width = static_cast<uint32_t>(frame_->width);
            decodedFrame.height = static_cast<uint32_t>(frame_->height);
            frameCallback_(decodedFrame);
        }

        av_frame_unref(frame_);
    }
}

DecodeStatus FFmpegD3D11VADecoder::Decode(std::span<const uint8_t> paddedFrame, int64_t frameId, bool render) {
    if (!codecContext_ || !parserContext_ || !packet_ || !frame_) {
        return ReportDecodeError("Decode initialization", AVERROR(EINVAL));
    }
    if (paddedFrame.size() <= AV_INPUT_BUFFER_PADDING_SIZE) {
        return ReportDecodeError("Decode input", AVERROR_INVALIDDATA);
    }

    const auto size = paddedFrame.size() - AV_INPUT_BUFFER_PADDING_SIZE;
    const auto padding = paddedFrame.last(AV_INPUT_BUFFER_PADDING_SIZE);
    if (size > static_cast<size_t>((std::numeric_limits<int>::max)()) ||
        std::any_of(padding.begin(), padding.end(), [](uint8_t value) { return value != 0; })) {
        return ReportDecodeError("Decode input", AVERROR_INVALIDDATA);
    }

    const auto inputSize = static_cast<int>(size);
    uint8_t* frameData = nullptr;
    int frameSize = 0;
    const int consumed = av_parser_parse2(parserContext_, codecContext_, &frameData, &frameSize,
                                         paddedFrame.data(), inputSize, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
    if (consumed < 0) return ReportDecodeError("av_parser_parse2", consumed);
    if (consumed != inputSize || frameSize != inputSize || frameData != paddedFrame.data()) {
        return ReportDecodeError("av_parser_parse2 complete frame", AVERROR_INVALIDDATA);
    }

    {
        const std::unique_ptr<AVPacket, decltype(&av_packet_unref)> packetView(packet_, av_packet_unref);
        packetView->data = frameData;
        packetView->size = frameSize;
        packetView->pts = frameId;
        int sendResult = avcodec_send_packet(codecContext_, packetView.get());
        if (sendResult == AVERROR(EAGAIN)) {
            const int receiveResult = ReceiveFrames(render);
            if (receiveResult != AVERROR(EAGAIN)) {
                return ReportDecodeError("avcodec_receive_frame", receiveResult);
            }
            sendResult = avcodec_send_packet(codecContext_, packetView.get());
        }
        if (sendResult < 0) {
            return ReportDecodeError("avcodec_send_packet", sendResult);
        }
    }

    const int receiveResult = ReceiveFrames(render);
    return receiveResult == AVERROR(EAGAIN) ?
        DecodeStatus::Accepted : ReportDecodeError("avcodec_receive_frame", receiveResult);
}
