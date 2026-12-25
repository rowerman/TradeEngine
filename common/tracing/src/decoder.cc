#include "te/tracing/decoder.h"

#include "mmap_ring_file.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace te::tracing {
namespace {

char PhaseToJson(std::uint8_t phase) noexcept {
  switch (phase) {
    case kBegin:
      return 'B';
    case kEnd:
      return 'E';
    case kInstant:
      return 'i';
    default:
      return 'i';
  }
}

std::string ResolveEventName(const TraceRecord& record,
                             const DecodeOptions& options) {
  if (options.event_name_lookup) {
    return options.event_name_lookup(record.event_id);
  }
  return "event_" + std::to_string(record.event_id);
}

std::string ResolveModuleName(const TraceRecord& record,
                              const DecodeOptions& options) {
  if (options.module_name_lookup) {
    return options.module_name_lookup(record.module_id);
  }
  return "module_" + std::to_string(record.module_id);
}

void AppendStringMember(std::string& json,
                        const char* key,
                        std::string_view value) {
  json.push_back('"');
  json.append(key);
  json.append("\":\"");
  json.append(TraceDecoder::EscapeJsonString(value));
  json.push_back('"');
}

void AppendUint64StringMember(std::string& json,
                              const char* key,
                              std::uint64_t value) {
  json.push_back('"');
  json.append(key);
  json.append("\":\"");
  json.append(std::to_string(value));
  json.push_back('"');
}

void AppendEvent(std::string& json,
                 const TraceRecord& record,
                 const DecodeOptions& options) {
  const char phase = PhaseToJson(record.phase);
  json.push_back('{');
  AppendStringMember(json, "name", ResolveEventName(record, options));
  json.push_back(',');
  AppendStringMember(json, "cat", ResolveModuleName(record, options));
  json.append(",\"ph\":\"");
  json.push_back(phase);
  json.append("\",\"ts\":");
  const std::uint64_t timestamp_fraction_ns = record.timestamp_ns % 1000u;
  json.append(std::to_string(record.timestamp_ns / 1000u));
  json.push_back('.');
  json.push_back(static_cast<char>('0' + timestamp_fraction_ns / 100u));
  json.push_back(
      static_cast<char>('0' + (timestamp_fraction_ns / 10u) % 10u));
  json.push_back(static_cast<char>('0' + timestamp_fraction_ns % 10u));
  json.append(",\"pid\":1,\"tid\":");
  json.append(std::to_string(record.thread_id));
  if (phase == 'i') {
    json.append(",\"s\":\"t\"");
  }
  json.append(",\"args\":{");
  AppendUint64StringMember(json, "timestamp_ns", record.timestamp_ns);
  json.push_back(',');
  AppendUint64StringMember(json, "trace_id", record.trace_id);
  json.push_back(',');
  AppendUint64StringMember(json, "span_id", record.span_id);
  json.push_back(',');
  AppendUint64StringMember(json, "parent_span_id", record.parent_span_id);
  json.push_back(',');
  AppendUint64StringMember(json, "arg0", record.arg0);
  json.push_back(',');
  AppendUint64StringMember(json, "arg1", record.arg1);
  json.push_back(',');
  AppendUint64StringMember(json, "sequence", record.sequence);
  json.push_back(',');
  AppendUint64StringMember(json, "thread_id", record.thread_id);
  json.push_back(',');
  AppendUint64StringMember(json, "event_id", record.event_id);
  json.push_back(',');
  AppendUint64StringMember(json, "module_id", record.module_id);
  json.push_back(',');
  AppendUint64StringMember(json, "phase", record.phase);
  json.append("}}");
}

}  // namespace

bool TraceDecoder::Matches(const TraceRecord& record,
                           const DecodeOptions& options) noexcept {
  if (options.trace_id.has_value() &&
      record.trace_id != options.trace_id.value()) {
    return false;
  }
  if (options.module_id.has_value() &&
      record.module_id != options.module_id.value()) {
    return false;
  }
  if (options.min_timestamp_ns.has_value() &&
      record.timestamp_ns < options.min_timestamp_ns.value()) {
    return false;
  }
  if (options.max_timestamp_ns.has_value() &&
      record.timestamp_ns > options.max_timestamp_ns.value()) {
    return false;
  }
  return true;
}

bool TraceDecoder::DecodeFile(const std::string& path,
                              std::vector<TraceRecord>& records,
                              const DecodeOptions& options,
                              DecodeStats* stats,
                              std::string* error) {
  records.clear();
  if (stats != nullptr) {
    *stats = {};
  }
  if (error != nullptr) {
    error->clear();
  }
  if (path.empty()) {
    if (error != nullptr) {
      *error = "input path is empty";
    }
    return false;
  }

  try {
    std::unique_ptr<internal::MmapRingFile> file =
        internal::MmapRingFile::OpenReadOnly(path);
    if (file == nullptr) {
      if (error != nullptr) {
        *error = "failed to open trace file: " + path;
      }
      return false;
    }

    internal::MmapRingFile::ReadStats read_stats;
    file->ReadLatest(records, &read_stats);
    if (stats != nullptr) {
      stats->valid_count = read_stats.valid_count;
      stats->skipped_empty = read_stats.skipped_empty;
      stats->skipped_torn = read_stats.skipped_torn;
      stats->skipped_corrupt = read_stats.skipped_corrupt;
      stats->matched_count = records.size();
    }

    const std::size_t valid_count = records.size();
    records.erase(
        std::remove_if(records.begin(),
                       records.end(),
                       [&options](const TraceRecord& record) {
                         return !Matches(record, options);
                       }),
        records.end());
    if (stats != nullptr) {
      stats->matched_count = records.size();
      stats->filtered_count = valid_count - records.size();
    }
    return true;
  } catch (const std::exception& exception) {
    records.clear();
    if (stats != nullptr) {
      *stats = {};
    }
    if (error != nullptr) {
      *error = exception.what();
    }
    return false;
  } catch (...) {
    records.clear();
    if (stats != nullptr) {
      *stats = {};
    }
    if (error != nullptr) {
      *error = "unknown error while decoding trace file";
    }
    return false;
  }
}

std::string TraceDecoder::EscapeJsonString(std::string_view value) {
  static constexpr char kHexDigits[] = "0123456789ABCDEF";
  std::string escaped;
  escaped.reserve(value.size());
  for (const char character : value) {
    const auto byte = static_cast<unsigned char>(character);
    switch (byte) {
      case '"':
        escaped.append("\\\"");
        break;
      case '\\':
        escaped.append("\\\\");
        break;
      case '\b':
        escaped.append("\\b");
        break;
      case '\f':
        escaped.append("\\f");
        break;
      case '\n':
        escaped.append("\\n");
        break;
      case '\r':
        escaped.append("\\r");
        break;
      case '\t':
        escaped.append("\\t");
        break;
      default:
        if (byte < 0x20u) {
          escaped.append("\\u00");
          escaped.push_back(kHexDigits[byte >> 4u]);
          escaped.push_back(kHexDigits[byte & 0x0Fu]);
        } else {
          escaped.push_back(character);
        }
        break;
    }
  }
  return escaped;
}

std::string TraceDecoder::ExportPerfettoJson(
    const std::vector<TraceRecord>& records,
    const DecodeOptions& options) {
  std::string json;
  json.reserve(32);
  json.append("{\"traceEvents\":[");
  bool first = true;
  for (const TraceRecord& record : records) {
    if (!Matches(record, options)) {
      continue;
    }
    if (!first) {
      json.push_back(',');
    }
    first = false;
    AppendEvent(json, record, options);
  }
  json.append("]}");
  return json;
}

bool DecodeFile(const std::string& path,
                std::vector<TraceRecord>& records,
                const DecodeOptions& options,
                DecodeStats* stats,
                std::string* error) {
  return TraceDecoder::DecodeFile(path, records, options, stats, error);
}

std::string EscapeJsonString(std::string_view value) {
  return TraceDecoder::EscapeJsonString(value);
}

std::string ExportPerfettoJson(const std::vector<TraceRecord>& records,
                               const DecodeOptions& options) {
  return TraceDecoder::ExportPerfettoJson(records, options);
}

}  // namespace te::tracing
