#ifndef TE_TRACING_DECODER_H
#define TE_TRACING_DECODER_H

#include "te/tracing/types.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace te::tracing {

using EventNameLookup =
    std::function<std::string(std::uint16_t event_id)>;
using ModuleNameLookup =
    std::function<std::string(std::uint8_t module_id)>;

struct DecodeOptions {
  std::optional<TraceId> trace_id;
  std::optional<std::uint8_t> module_id;
  std::optional<std::uint64_t> min_timestamp_ns;
  std::optional<std::uint64_t> max_timestamp_ns;
  EventNameLookup event_name_lookup;
  ModuleNameLookup module_name_lookup;
};

struct DecodeStats {
  std::size_t valid_count = 0;
  std::size_t matched_count = 0;
  std::size_t filtered_count = 0;
  std::size_t skipped_empty = 0;
  std::size_t skipped_torn = 0;
  std::size_t skipped_corrupt = 0;

  [[nodiscard]] std::size_t total_skipped() const noexcept {
    return skipped_empty + skipped_torn + skipped_corrupt;
  }
};

class TraceDecoder final {
 public:
  TraceDecoder() = delete;

  [[nodiscard]] static bool Matches(
      const TraceRecord& record,
      const DecodeOptions& options) noexcept;

  [[nodiscard]] static bool DecodeFile(
      const std::string& path,
      std::vector<TraceRecord>& records,
      const DecodeOptions& options = {},
      DecodeStats* stats = nullptr,
      std::string* error = nullptr);

  [[nodiscard]] static std::string EscapeJsonString(
      std::string_view value);

  [[nodiscard]] static std::string ExportPerfettoJson(
      const std::vector<TraceRecord>& records,
      const DecodeOptions& options = {});
};

[[nodiscard]] bool DecodeFile(
    const std::string& path,
    std::vector<TraceRecord>& records,
    const DecodeOptions& options = {},
    DecodeStats* stats = nullptr,
    std::string* error = nullptr);

[[nodiscard]] std::string EscapeJsonString(std::string_view value);

[[nodiscard]] std::string ExportPerfettoJson(
    const std::vector<TraceRecord>& records,
    const DecodeOptions& options = {});

}  // namespace te::tracing

#endif  // TE_TRACING_DECODER_H
