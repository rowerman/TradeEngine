#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "riskgate/common/double_buffer.h"
#include "riskgate/common/risk_config.h"

namespace riskgate {

inline constexpr std::string_view kRiskConfigKvKey = "rg/cfg/risk_rules";

enum class ConfigKvGetStatus {
  kOk,
  kNotFound,
  kError,
};

// 配置存储使用的同步 KV 端口。
class RiskConfigKvClient {
 public:
  virtual ~RiskConfigKvClient() = default;

  virtual ConfigKvGetStatus Get(std::string_view key,
                                std::string* value) = 0;
  virtual bool Put(std::string_view key, std::string_view value) = 0;
};

enum class ConfigLoadStatus {
  kOk,
  kNotFound,
  kInvalidData,
  kError,
};

namespace detail {

inline constexpr std::uint32_t kConfigMagic = 0x46434752U;
inline constexpr std::uint32_t kConfigFormatVersion = 3U;
inline constexpr std::size_t kMinimumConfigSize = 60;

inline void AppendU32(std::string& output, std::uint32_t value) {
  for (std::uint32_t index = 0; index < 4; ++index) {
    output.push_back(
        static_cast<char>((value >> (index * 8U)) & 0xFFU));
  }
}

inline void AppendU64(std::string& output, std::uint64_t value) {
  for (std::uint32_t index = 0; index < 8; ++index) {
    output.push_back(
        static_cast<char>((value >> (index * 8U)) & 0xFFU));
  }
}

inline bool ReadU32(std::string_view input, std::size_t& offset,
                    std::uint32_t* value) {
  if (value == nullptr || offset > input.size() ||
      input.size() - offset < sizeof(std::uint32_t)) {
    return false;
  }
  std::uint32_t decoded = 0;
  for (std::uint32_t index = 0; index < 4; ++index) {
    decoded |= static_cast<std::uint32_t>(
                   static_cast<unsigned char>(input[offset + index]))
               << (index * 8U);
  }
  offset += sizeof(std::uint32_t);
  *value = decoded;
  return true;
}

inline bool ReadU64(std::string_view input, std::size_t& offset,
                    std::uint64_t* value) {
  if (value == nullptr || offset > input.size() ||
      input.size() - offset < sizeof(std::uint64_t)) {
    return false;
  }
  std::uint64_t decoded = 0;
  for (std::uint32_t index = 0; index < 8; ++index) {
    decoded |= static_cast<std::uint64_t>(
                   static_cast<unsigned char>(input[offset + index]))
               << (index * 8U);
  }
  offset += sizeof(std::uint64_t);
  *value = decoded;
  return true;
}

inline std::uint32_t Crc32(std::string_view input) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (const char value : input) {
    crc ^= static_cast<unsigned char>(value);
    for (std::uint32_t bit = 0; bit < 8; ++bit) {
      const std::uint32_t mask =
          static_cast<std::uint32_t>(-(crc & 1U));
      crc = (crc >> 1U) ^ (0xEDB88320U & mask);
    }
  }
  return ~crc;
}

}  // namespace detail

// 管理配置 KV 持久化和内存双缓冲发布。
class ConfigKvStore {
 public:
  using ReadGuard = DoubleBuffer<RiskConfig>::ReadGuard;

  explicit ConfigKvStore(
      RiskConfigKvClient& client,
      const RiskConfig& initial_config = RiskConfig{})
      : buffer_(initial_config), client_(client) {}

  ConfigKvStore(const ConfigKvStore&) = delete;
  ConfigKvStore& operator=(const ConfigKvStore&) = delete;

  ConfigLoadStatus Load() {
    std::lock_guard update_lock(update_mutex_);
    std::string payload;
    const ConfigKvGetStatus get_status =
        client_.Get(kRiskConfigKvKey, &payload);
    if (get_status == ConfigKvGetStatus::kNotFound) {
      return ConfigLoadStatus::kNotFound;
    }
    if (get_status != ConfigKvGetStatus::kOk) {
      return ConfigLoadStatus::kError;
    }

    RiskConfig loaded;
    if (!Deserialize(payload, &loaded)) {
      return ConfigLoadStatus::kInvalidData;
    }
    buffer_.Update(loaded);
    return ConfigLoadStatus::kOk;
  }

  bool Update(const RiskConfig& new_config) {
    if (!new_config.IsValid()) {
      return false;
    }

    std::lock_guard update_lock(update_mutex_);
    RiskConfig next_config = new_config;
    {
      const ReadGuard current = buffer_.AcquireRead();
      if (current->version == std::numeric_limits<std::uint64_t>::max()) {
        return false;
      }
      next_config.version = current->version + 1;
    }

    const std::optional<std::string> payload = Serialize(next_config);
    if (!payload.has_value() ||
        !client_.Put(kRiskConfigKvKey, *payload)) {
      return false;
    }
    buffer_.Update(next_config);
    return true;
  }

  ReadGuard AcquireRead() const { return buffer_.AcquireRead(); }

  static std::optional<std::string> Serialize(const RiskConfig& config) {
    if (!config.IsValid() ||
        config.symbol_limits.size() >
            std::numeric_limits<std::uint32_t>::max()) {
      return std::nullopt;
    }

    std::vector<std::pair<trading::SymbolId, const SymbolLimitConfig*>>
        symbols;
    symbols.reserve(config.symbol_limits.size());
    for (const auto& [symbol_id, limit] : config.symbol_limits) {
      symbols.emplace_back(symbol_id, &limit);
    }
    std::sort(symbols.begin(), symbols.end(),
              [](const auto& lhs, const auto& rhs) {
                return lhs.first < rhs.first;
              });

    std::string payload;
    payload.reserve(60 + symbols.size() * 36);
    detail::AppendU32(payload, detail::kConfigMagic);
    detail::AppendU32(payload, detail::kConfigFormatVersion);
    detail::AppendU64(payload, config.version);
    detail::AppendU64(payload, static_cast<std::uint64_t>(config.max_order_qty));
    detail::AppendU64(
        payload, static_cast<std::uint64_t>(config.max_order_notional));
    detail::AppendU32(payload, config.max_orders_per_sec);
    detail::AppendU32(payload, config.max_cancels_per_sec);
    detail::AppendU32(payload, config.max_cancel_ratio_bps);
    detail::AppendU32(payload, config.min_cancel_ratio_samples);
    detail::AppendU32(payload, config.price_cage_ratio_bps);
    detail::AppendU32(payload, static_cast<std::uint32_t>(symbols.size()));

    for (const auto& [symbol_id, limit] : symbols) {
      detail::AppendU32(payload, symbol_id);
      detail::AppendU64(
          payload, static_cast<std::uint64_t>(limit->prev_close_price));
      detail::AppendU64(
          payload, static_cast<std::uint64_t>(limit->upper_limit_price));
      detail::AppendU64(
          payload, static_cast<std::uint64_t>(limit->lower_limit_price));
      detail::AppendU64(
          payload, static_cast<std::uint64_t>(limit->tick_size));
    }

    const std::uint32_t checksum =
        detail::Crc32(std::string_view(payload.data(), payload.size()));
    detail::AppendU32(payload, checksum);
    return payload;
  }

  static bool Deserialize(std::string_view payload, RiskConfig* config) {
    if (config == nullptr ||
        payload.size() < detail::kMinimumConfigSize) {
      return false;
    }

    const std::size_t checksum_offset =
        payload.size() - sizeof(std::uint32_t);
    std::size_t checksum_read_offset = checksum_offset;
    std::uint32_t stored_checksum = 0;
    if (!detail::ReadU32(payload, checksum_read_offset, &stored_checksum) ||
        detail::Crc32(payload.substr(0, checksum_offset)) != stored_checksum) {
      return false;
    }

    std::size_t offset = 0;
    std::uint32_t magic = 0;
    std::uint32_t format_version = 0;
    if (!detail::ReadU32(payload, offset, &magic) ||
        magic != detail::kConfigMagic ||
        !detail::ReadU32(payload, offset, &format_version) ||
        format_version != detail::kConfigFormatVersion) {
      return false;
    }

    RiskConfig decoded;
    std::uint64_t value64 = 0;
    std::uint32_t value32 = 0;
    if (!detail::ReadU64(payload, offset, &decoded.version) ||
        !detail::ReadU64(payload, offset, &value64)) {
      return false;
    }
    decoded.max_order_qty = static_cast<trading::Qty>(value64);
    if (!detail::ReadU64(payload, offset, &value64)) {
      return false;
    }
    decoded.max_order_notional = static_cast<trading::Price>(value64);
    if (!detail::ReadU32(payload, offset, &decoded.max_orders_per_sec) ||
        !detail::ReadU32(payload, offset, &decoded.max_cancels_per_sec) ||
        !detail::ReadU32(payload, offset, &decoded.max_cancel_ratio_bps) ||
        !detail::ReadU32(payload, offset,
                          &decoded.min_cancel_ratio_samples) ||
        !detail::ReadU32(payload, offset,
                         &decoded.price_cage_ratio_bps) ||
        !detail::ReadU32(payload, offset, &value32)) {
      return false;
    }

    const std::size_t available_symbol_bytes =
        checksum_offset - offset;
    if (value32 > available_symbol_bytes / 36 ||
        offset + static_cast<std::size_t>(value32) * 36 != checksum_offset) {
      return false;
    }

    trading::SymbolId previous_symbol_id = 0;
    bool has_previous_symbol = false;
    for (std::uint32_t index = 0; index < value32; ++index) {
      trading::SymbolId symbol_id = 0;
      SymbolLimitConfig limit;
      if (!detail::ReadU32(payload, offset, &symbol_id) ||
          (has_previous_symbol && symbol_id <= previous_symbol_id)) {
        return false;
      }

      std::uint64_t prev_close = 0;
      std::uint64_t upper_limit = 0;
      std::uint64_t lower_limit = 0;
      std::uint64_t tick_size = 0;
      if (!detail::ReadU64(payload, offset, &prev_close) ||
          !detail::ReadU64(payload, offset, &upper_limit) ||
          !detail::ReadU64(payload, offset, &lower_limit) ||
          !detail::ReadU64(payload, offset, &tick_size)) {
        return false;
      }

      limit.prev_close_price = static_cast<trading::Price>(prev_close);
      limit.upper_limit_price = static_cast<trading::Price>(upper_limit);
      limit.lower_limit_price = static_cast<trading::Price>(lower_limit);
      limit.tick_size = static_cast<trading::Price>(tick_size);
      decoded.symbol_limits.emplace(symbol_id, limit);
      previous_symbol_id = symbol_id;
      has_previous_symbol = true;
    }

    if (offset != checksum_offset || !decoded.IsValid()) {
      return false;
    }
    *config = std::move(decoded);
    return true;
  }

 private:
  DoubleBuffer<RiskConfig> buffer_;
  RiskConfigKvClient& client_;
  std::mutex update_mutex_;
};

}  // namespace riskgate
