#include "te/tracing/decoder.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using te::tracing::DecodeOptions;
using te::tracing::DecodeStats;
using te::tracing::ExportPerfettoJson;
using te::tracing::TraceDecoder;
using te::tracing::TraceRecord;

struct CliOptions {
  std::string input_path;
  std::string output_path;
  std::optional<std::uint64_t> trace_id;
  std::optional<std::uint8_t> module_id;
  std::optional<std::uint64_t> min_timestamp_ns;
  std::optional<std::uint64_t> max_timestamp_ns;
  std::unordered_map<std::uint16_t, std::string> event_names;
  std::unordered_map<std::uint8_t, std::string> module_names;
};

void PrintUsage(FILE* output) {
  std::fputs(
      "Usage: te_trace_dump [OPTIONS] [path.trc]\n"
      "\n"
      "Decode a .trc ring file and write Chrome Trace Event / Perfetto JSON.\n"
      "\n"
      "Options:\n"
      "  --input <path>            Input .trc file (alternative to positional)\n"
      "  --output <path>           Output JSON file (default: stdout)\n"
      "  --trace-id <uint64>       Include only records with this trace ID\n"
      "  --module-id <uint8>       Include only this module ID (0-255)\n"
      "  --min-ts-ns <uint64>      Inclusive minimum timestamp in nanoseconds\n"
      "  --max-ts-ns <uint64>      Inclusive maximum timestamp in nanoseconds\n"
      "  --event-name <id>=<name>  Override an event name (repeatable)\n"
      "  --module-name <id>=<name> Override a module name (repeatable)\n"
      "  --help                    Show this help\n",
      output);
}

bool ParseUint64(std::string_view text, std::uint64_t& value) {
  if (text.empty()) {
    return false;
  }
  std::uint64_t parsed = 0;
  for (const char character : text) {
    if (character < '0' || character > '9') {
      return false;
    }
    const std::uint64_t digit =
        static_cast<std::uint64_t>(character - '0');
    if (parsed >
        (std::numeric_limits<std::uint64_t>::max() - digit) / 10u) {
      return false;
    }
    parsed = parsed * 10u + digit;
  }
  value = parsed;
  return true;
}

bool ParseNameOverride(std::string_view spec,
                       std::uint64_t max_id,
                       std::uint64_t& id,
                       std::string& name) {
  const std::size_t separator = spec.find('=');
  if (separator == std::string_view::npos || separator == 0) {
    return false;
  }
  if (!ParseUint64(spec.substr(0, separator), id) || id > max_id) {
    return false;
  }
  name.assign(spec.substr(separator + 1));
  return true;
}

bool WriteAll(int fd, const char* data, std::size_t size) {
  std::size_t written = 0;
  while (written < size) {
    const ssize_t result =
        ::write(fd, data + written, size - written);
    if (result > 0) {
      written += static_cast<std::size_t>(result);
      continue;
    }
    if (result < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool ParseArgs(int argc,
               char** argv,
               CliOptions& options,
               bool& show_help) {
  show_help = false;
  bool positional_only = false;
  for (int index = 1; index < argc; ++index) {
    const std::string argument(argv[index]);
    if (!positional_only && argument == "--") {
      positional_only = true;
      continue;
    }
    if (!positional_only && (argument == "--help" || argument == "-h")) {
      show_help = true;
      return true;
    }
    if (positional_only || argument.empty() || argument[0] != '-') {
      if (!options.input_path.empty()) {
        std::fprintf(stderr,
                     "te_trace_dump: multiple input files supplied\n");
        return false;
      }
      options.input_path = argument;
      continue;
    }

    std::string option = argument;
    std::optional<std::string> inline_value;
    if (argument.rfind("--", 0) == 0) {
      const std::size_t equals = argument.find('=');
      if (equals != std::string::npos) {
        option = argument.substr(0, equals);
        inline_value = argument.substr(equals + 1);
      }
    }

    const auto next_value = [&](std::string& value) -> bool {
      if (inline_value.has_value()) {
        value = inline_value.value();
        return true;
      }
      if (index + 1 >= argc) {
        std::fprintf(stderr,
                     "te_trace_dump: missing value for %s\n",
                     option.c_str());
        return false;
      }
      value = argv[++index];
      return true;
    };

    if (option == "--input") {
      std::string value;
      if (!next_value(value)) {
        return false;
      }
      if (value.empty() || !options.input_path.empty()) {
        std::fprintf(stderr,
                     value.empty()
                         ? "te_trace_dump: --input requires a path\n"
                         : "te_trace_dump: multiple input files supplied\n");
        return false;
      }
      options.input_path = std::move(value);
      continue;
    }
    if (option == "--output") {
      std::string value;
      if (!next_value(value)) {
        return false;
      }
      if (value.empty()) {
        std::fprintf(stderr,
                     "te_trace_dump: --output requires a path\n");
        return false;
      }
      options.output_path = std::move(value);
      continue;
    }
    if (option == "--trace-id" || option == "--min-ts-ns" ||
        option == "--max-ts-ns") {
      std::string value;
      if (!next_value(value)) {
        return false;
      }
      std::uint64_t parsed = 0;
      if (!ParseUint64(value, parsed)) {
        std::fprintf(stderr,
                     "te_trace_dump: invalid numeric value for %s: %s\n",
                     option.c_str(),
                     value.c_str());
        return false;
      }
      if (option == "--trace-id") {
        options.trace_id = parsed;
      } else if (option == "--min-ts-ns") {
        options.min_timestamp_ns = parsed;
      } else {
        options.max_timestamp_ns = parsed;
      }
      continue;
    }
    if (option == "--module-id") {
      std::string value;
      if (!next_value(value)) {
        return false;
      }
      std::uint64_t parsed = 0;
      if (!ParseUint64(value, parsed) ||
          parsed > std::numeric_limits<std::uint8_t>::max()) {
        std::fprintf(stderr,
                     "te_trace_dump: invalid module ID: %s\n",
                     value.c_str());
        return false;
      }
      options.module_id = static_cast<std::uint8_t>(parsed);
      continue;
    }
    if (option == "--event-name" || option == "--module-name") {
      std::string value;
      if (!next_value(value)) {
        return false;
      }
      const std::uint64_t max_id =
          option == "--event-name"
              ? std::numeric_limits<std::uint16_t>::max()
              : std::numeric_limits<std::uint8_t>::max();
      std::uint64_t id = 0;
      std::string name;
      if (!ParseNameOverride(value, max_id, id, name)) {
        std::fprintf(stderr,
                     "te_trace_dump: invalid %s override: %s\n",
                     option.c_str(),
                     value.c_str());
        return false;
      }
      if (option == "--event-name") {
        options.event_names[static_cast<std::uint16_t>(id)] =
            std::move(name);
      } else {
        options.module_names[static_cast<std::uint8_t>(id)] =
            std::move(name);
      }
      continue;
    }

    std::fprintf(stderr,
                 "te_trace_dump: unknown option: %s\n",
                 argument.c_str());
    return false;
  }
  return true;
}

int Run(int argc, char** argv) {
  CliOptions cli;
  bool show_help = false;
  if (!ParseArgs(argc, argv, cli, show_help)) {
    return 2;
  }
  if (show_help) {
    PrintUsage(stdout);
    return 0;
  }
  if (cli.input_path.empty()) {
    std::fprintf(stderr,
                 "te_trace_dump: missing input .trc file\n");
    return 2;
  }

  DecodeOptions decode_options;
  decode_options.trace_id = cli.trace_id;
  decode_options.module_id = cli.module_id;
  decode_options.min_timestamp_ns = cli.min_timestamp_ns;
  decode_options.max_timestamp_ns = cli.max_timestamp_ns;
  if (!cli.event_names.empty()) {
    decode_options.event_name_lookup =
        [&cli](std::uint16_t event_id) {
          const auto found = cli.event_names.find(event_id);
          if (found != cli.event_names.end()) {
            return found->second;
          }
          return "event_" + std::to_string(event_id);
        };
  }
  if (!cli.module_names.empty()) {
    decode_options.module_name_lookup =
        [&cli](std::uint8_t module_id) {
          const auto found = cli.module_names.find(module_id);
          if (found != cli.module_names.end()) {
            return found->second;
          }
          return "module_" + std::to_string(module_id);
        };
  }

  std::vector<TraceRecord> records;
  DecodeStats stats;
  std::string error;
  if (!TraceDecoder::DecodeFile(cli.input_path,
                                records,
                                decode_options,
                                &stats,
                                &error)) {
    std::fprintf(stderr,
                 "te_trace_dump: %s\n",
                 error.c_str());
    return 1;
  }
  if (stats.total_skipped() != 0) {
    std::fprintf(stderr,
                 "te_trace_dump: skipped empty=%zu torn=%zu corrupt=%zu\n",
                 stats.skipped_empty,
                 stats.skipped_torn,
                 stats.skipped_corrupt);
  }

  std::string json = ExportPerfettoJson(records, decode_options);
  json.push_back('\n');

  int output_fd = STDOUT_FILENO;
  bool close_output = false;
  if (!cli.output_path.empty()) {
    output_fd =
        ::open(cli.output_path.c_str(),
               O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
               0644);
    if (output_fd < 0) {
      std::fprintf(stderr,
                   "te_trace_dump: cannot open output '%s': %s\n",
                   cli.output_path.c_str(),
                   std::strerror(errno));
      return 1;
    }
    close_output = true;
  }

  const bool wrote =
      WriteAll(output_fd, json.data(), json.size());
  const int write_error = wrote ? 0 : errno;
  const int close_result =
      close_output ? ::close(output_fd) : 0;
  if (!wrote || close_result != 0) {
    const int error_number =
        !wrote ? write_error : errno;
    std::fprintf(stderr,
                 "te_trace_dump: failed to write output: %s\n",
                 std::strerror(error_number));
    return 1;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return Run(argc, argv);
  } catch (const std::exception& exception) {
    std::fprintf(stderr,
                 "te_trace_dump: %s\n",
                 exception.what());
    return 1;
  } catch (...) {
    std::fprintf(stderr,
                 "te_trace_dump: unexpected failure\n");
    return 1;
  }
}
