#pragma once

#include <cstdint>

namespace te::sbe {

enum class Endianness : std::uint8_t { kLittle, kBig };

enum class CodecStatus : std::uint8_t {
    kOk = 0,
    kNeedMoreData,
    kTruncated,
    kOverflow,
    kInvalidLength,
    kInvalidMagic,
    kVersionMismatch,
    kSchemaMismatch,
    kTemplateMismatch,
    kChecksumMismatch,
    kGroupCountOverflow,
    kMaxDepthExceeded,
    kDivideByZero,
};

[[nodiscard]] constexpr const char* ToString(CodecStatus status) noexcept {
    switch (status) {
        case CodecStatus::kOk:
            return "kOk";
        case CodecStatus::kNeedMoreData:
            return "kNeedMoreData";
        case CodecStatus::kTruncated:
            return "kTruncated";
        case CodecStatus::kOverflow:
            return "kOverflow";
        case CodecStatus::kInvalidLength:
            return "kInvalidLength";
        case CodecStatus::kInvalidMagic:
            return "kInvalidMagic";
        case CodecStatus::kVersionMismatch:
            return "kVersionMismatch";
        case CodecStatus::kSchemaMismatch:
            return "kSchemaMismatch";
        case CodecStatus::kTemplateMismatch:
            return "kTemplateMismatch";
        case CodecStatus::kChecksumMismatch:
            return "kChecksumMismatch";
        case CodecStatus::kGroupCountOverflow:
            return "kGroupCountOverflow";
        case CodecStatus::kMaxDepthExceeded:
            return "kMaxDepthExceeded";
        case CodecStatus::kDivideByZero:
            return "kDivideByZero";
    }
    return "kUnknown";
}

}  // namespace te::sbe
