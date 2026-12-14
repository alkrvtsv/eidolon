#pragma once

#include "protocol.h"
#include <algorithm>
#include <array>
#include <limits>
#include <vector>

namespace Hevc {

inline constexpr uint8_t IDR_W_RADL = 19;
inline constexpr uint8_t IDR_N_LP = 20;
inline constexpr uint8_t VPS = 32;
inline constexpr uint8_t SPS = 33;
inline constexpr uint8_t PPS = 34;
inline constexpr uint8_t AUD = 35;
inline constexpr uint8_t FU = 49;
inline constexpr std::array<uint8_t, 4> START_CODE{0, 0, 0, 1};

inline uint8_t NalType(uint8_t header) noexcept {
    return (header >> 1) & 0x3f;
}

inline bool IsIdr(uint8_t type) noexcept {
    return type == IDR_W_RADL || type == IDR_N_LP;
}

struct PictureSize {
    uint32_t width{0};
    uint32_t height{0};
    bool operator==(const PictureSize&) const = default;
};

class RbspReader {
public:
    explicit RbspReader(std::span<const uint8_t> bytes) noexcept : bytes_(bytes) {}

    std::optional<uint32_t> Read(unsigned count) noexcept {
        uint32_t value = 0;
        for (unsigned index = 0; index < count; ++index) {
            if (bitsLeft_ == 0 && !ReadByte()) return std::nullopt;
            value = (value << 1) | ((byte_ >> --bitsLeft_) & 1);
        }
        return value;
    }

    bool Skip(unsigned count) noexcept {
        while (count > 8) {
            if (!Read(8)) return false;
            count -= 8;
        }
        return Read(count).has_value();
    }

    std::optional<uint32_t> ReadId(uint32_t limit) noexcept {
        unsigned zeros = 0;
        for (;;) {
            const auto bit = Read(1);
            if (!bit) return std::nullopt;
            if (*bit != 0) break;
            if (++zeros == 32 || (uint32_t{1} << zeros) > limit) return std::nullopt;
        }
        const auto suffix = Read(zeros);
        if (!suffix) return std::nullopt;
        const auto value = (uint32_t{1} << zeros) - 1 + *suffix;
        return value < limit ? std::optional{value} : std::nullopt;
    }

private:
    bool ReadByte() noexcept {
        if (offset_ == bytes_.size()) return false;
        byte_ = bytes_[offset_++];
        if (zeroBytes_ == 2 && byte_ == 3) {
            if (offset_ == bytes_.size() || bytes_[offset_] > 3) return false;
            zeroBytes_ = 0;
            byte_ = bytes_[offset_++];
        }
        zeroBytes_ = byte_ == 0 ? (std::min)(zeroBytes_ + 1, 2u) : 0;
        bitsLeft_ = 8;
        return true;
    }

    std::span<const uint8_t> bytes_;
    size_t offset_{0};
    unsigned zeroBytes_{0};
    unsigned bitsLeft_{0};
    uint8_t byte_{0};
};

class Recovery {
public:
    bool Prepare(std::vector<uint8_t>& accessUnit, PictureSize& pictureSize) {
        constexpr unsigned NAL_HEADER_SIZE = 2;
        if (accessUnit.size() > ProtocolLimits::VIDEO_FRAME_BYTES) return false;
        std::optional<uint32_t> pictureId;
        uint8_t pictureType = 0;
        bool hasOtherPicture = false;
        size_t prefixOffset = 0;
        ++unitNumber_;

        const auto bytes = std::span<const uint8_t>{accessUnit};
        size_t start = 0;
        while (start < bytes.size()) {
            if (bytes.size() - start <= START_CODE.size() + NAL_HEADER_SIZE) return false;
            const auto header = start + START_CODE.size();
            const auto boundary = std::search(bytes.begin() + header + NAL_HEADER_SIZE, bytes.end(),
                                              START_CODE.begin(), START_CODE.end());
            const auto end = static_cast<size_t>(boundary - bytes.begin());
            if (end <= header + NAL_HEADER_SIZE) return false;

            const auto type = NalType(bytes[header]);
            RbspReader rbsp(bytes.subspan(header + NAL_HEADER_SIZE, end - header - NAL_HEADER_SIZE));
            if (type >= VPS && type <= PPS) {
                if (pictureId || hasOtherPicture || !StoreParameterSet(type, rbsp, bytes.subspan(start, end - start), start)) {
                    return false;
                }
            } else if (IsIdr(type)) {
                const auto firstSlice = rbsp.Read(1);
                if (!firstSlice || *firstSlice != static_cast<unsigned>(!pictureId) || !rbsp.Skip(1) ||
                    hasOtherPicture || (pictureId && pictureType != type)) return false;
                const auto id = rbsp.ReadId(static_cast<uint32_t>(pps_.size()));
                if (!id || (pictureId && pictureId != id) || !rbsp.Skip(8)) return false;
                pictureId = id;
                pictureType = type;
            } else if (type < VPS) {
                hasOtherPicture = true;
                if (pictureId) return false;
            } else if (type == AUD && start == 0) {
                prefixOffset = end;
            }
            start = end;
        }
        if (!pictureId) return false;

        const auto& pps = pps_[*pictureId];
        if (pps.bytes.empty()) return false;
        const auto& sps = sps_[pps.parentId];
        if (sps.bytes.empty()) return false;
        const auto& vps = vps_[sps.parentId];
        if (vps.bytes.empty()) return false;
        if (!sps.pictureSize) return false;
        if (vps.unit == unitNumber_ && sps.unit == unitNumber_ && pps.unit == unitNumber_ &&
            vps.offset < sps.offset && sps.offset < pps.offset) {
            pictureSize = *sps.pictureSize;
            return true;
        }

        const size_t prefixSize = vps.bytes.size() + sps.bytes.size() + pps.bytes.size();
        if (prefixSize > ProtocolLimits::VIDEO_FRAME_BYTES - accessUnit.size()) return false;
        std::vector<uint8_t> recoveryUnit;
        recoveryUnit.reserve(prefixSize + accessUnit.size());
        const auto prefixPosition = accessUnit.begin() + prefixOffset;
        recoveryUnit.insert(recoveryUnit.end(), accessUnit.begin(), prefixPosition);
        for (const auto* parameterSet : {&vps, &sps, &pps}) {
            recoveryUnit.insert(recoveryUnit.end(), parameterSet->bytes.begin(), parameterSet->bytes.end());
        }
        recoveryUnit.insert(recoveryUnit.end(), prefixPosition, accessUnit.end());
        accessUnit.swap(recoveryUnit);
        pictureSize = *sps.pictureSize;
        return true;
    }

private:
    struct ParameterSet {
        std::vector<uint8_t> bytes;
        uint32_t parentId{0};
        uint64_t unit{0};
        size_t offset{0};
        std::optional<PictureSize> pictureSize;
    };

    bool Save(ParameterSet& parameterSet, uint32_t parentId, std::span<const uint8_t> nal, size_t offset,
              std::optional<PictureSize> pictureSize = std::nullopt) {
        const auto remaining = cachedBytes_ - parameterSet.bytes.size();
        if (nal.size() > ProtocolLimits::VIDEO_FRAME_BYTES - remaining) return false;
        std::vector<uint8_t>(nal.begin(), nal.end()).swap(parameterSet.bytes);
        parameterSet.parentId = parentId;
        parameterSet.unit = unitNumber_;
        parameterSet.offset = offset;
        parameterSet.pictureSize = pictureSize;
        cachedBytes_ = remaining + nal.size();
        return true;
    }

    static std::optional<PictureSize> ParsePictureSize(RbspReader& rbsp) noexcept {
        constexpr auto limit = (std::numeric_limits<uint32_t>::max)();
        const auto chroma = rbsp.ReadId(4);
        if (!chroma || (*chroma == 3 && !rbsp.Skip(1))) return std::nullopt;
        const auto width = rbsp.ReadId(limit);
        const auto height = rbsp.ReadId(limit);
        const auto cropped = rbsp.Read(1);
        if (!width || !height || !cropped || *width == 0 || *height == 0) return std::nullopt;
        if (*cropped == 0) return PictureSize{*width, *height};

        const auto left = rbsp.ReadId(limit);
        const auto right = rbsp.ReadId(limit);
        const auto top = rbsp.ReadId(limit);
        const auto bottom = rbsp.ReadId(limit);
        if (!left || !right || !top || !bottom) return std::nullopt;

        const uint64_t cropWidth = (static_cast<uint64_t>(*left) + *right) * ((*chroma == 1 || *chroma == 2) ? 2 : 1);
        const uint64_t cropHeight = (static_cast<uint64_t>(*top) + *bottom) * (*chroma == 1 ? 2 : 1);
        if (cropWidth >= *width || cropHeight >= *height) return std::nullopt;
        return PictureSize{*width - static_cast<uint32_t>(cropWidth), *height - static_cast<uint32_t>(cropHeight)};
    }

    bool StoreParameterSet(uint8_t type, RbspReader& rbsp, std::span<const uint8_t> nal, size_t offset) {
        if (type == VPS) {
            const auto id = rbsp.Read(4);
            return id && Save(vps_[*id], 0, nal, offset);
        }
        if (type == SPS) {
            const auto vpsId = rbsp.Read(4);
            const auto subLayers = rbsp.Read(3);
            if (!vpsId || !subLayers || *subLayers > 6 || !rbsp.Skip(1) ||
                !SkipProfileTierLevel(rbsp, *subLayers)) return false;
            const auto id = rbsp.ReadId(static_cast<uint32_t>(sps_.size()));
            if (!id) return false;
            const auto pictureSize = ParsePictureSize(rbsp);
            return pictureSize && Save(sps_[*id], *vpsId, nal, offset, pictureSize);
        }
        const auto id = rbsp.ReadId(static_cast<uint32_t>(pps_.size()));
        const auto spsId = rbsp.ReadId(static_cast<uint32_t>(sps_.size()));
        return id && spsId && Save(pps_[*id], *spsId, nal, offset);
    }

    static bool SkipProfileTierLevel(RbspReader& rbsp, uint32_t subLayers) noexcept {
        if (!rbsp.Skip(96)) return false;
        std::array<uint32_t, 6> flags{};
        for (uint32_t layer = 0; layer < subLayers; ++layer) {
            const auto flag = rbsp.Read(2);
            if (!flag) return false;
            flags[layer] = *flag;
        }
        if (subLayers != 0 && !rbsp.Skip(2 * (8 - subLayers))) return false;
        for (uint32_t layer = 0; layer < subLayers; ++layer) {
            if (((flags[layer] & 2) != 0 && !rbsp.Skip(88)) ||
                ((flags[layer] & 1) != 0 && !rbsp.Skip(8))) return false;
        }
        return true;
    }

    std::array<ParameterSet, 16> vps_;
    std::array<ParameterSet, 16> sps_;
    std::array<ParameterSet, 64> pps_;
    size_t cachedBytes_{0};
    uint64_t unitNumber_{0};
};

}
