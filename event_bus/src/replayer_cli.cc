#include <charconv>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

#include "event_bus/replayer.h"
#include "matchcore/book/order_book.h"

namespace {

using ReplayBook = matchcore::OrderBook<65'536>;

struct CliOptions {
  std::string journal_name;
  event_bus::ReplayOptions replay;
};

enum class ParseStatus {
  kOk,
  kHelp,
  kError,
};

void PrintUsage(std::ostream& output) {
  output
      << "用法: event_bus_replayer --journal NAME "
         "[--expected-first-seq N] [--max-records N]\n";
}

bool ParsePositive(std::string_view input, std::uint64_t& value) {
  if (input.empty()) {
    return false;
  }
  const char* const begin = input.data();
  const char* const end = begin + input.size();
  const auto [position, error] =
      std::from_chars(begin, end, value);
  return error == std::errc{} && position == end && value != 0;
}

ParseStatus ParseArgs(int argc, char** argv, CliOptions& options,
                      std::string& error) {
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument = argv[index];
    if (argument == "--help" || argument == "-h") {
      return ParseStatus::kHelp;
    }
    if (index + 1 >= argc) {
      error = "参数缺少取值: " + std::string(argument);
      return ParseStatus::kError;
    }
    const std::string_view value = argv[++index];
    if (argument == "--journal") {
      options.journal_name = value;
      continue;
    }
    if (argument == "--expected-first-seq") {
      if (!ParsePositive(
              value, options.replay.expected_first_sequence)) {
        error = "--expected-first-seq 必须是正整数";
        return ParseStatus::kError;
      }
      continue;
    }
    if (argument == "--max-records") {
      if (!ParsePositive(value, options.replay.max_records)) {
        error = "--max-records 必须是正整数";
        return ParseStatus::kError;
      }
      continue;
    }
    error = "未知参数: " + std::string(argument);
    return ParseStatus::kError;
  }
  if (options.journal_name.empty()) {
    error = "缺少 --journal";
    return ParseStatus::kError;
  }
  return ParseStatus::kOk;
}

std::string JsonString(std::string_view value) {
  std::string encoded = "\"";
  for (const char character : value) {
    switch (character) {
      case '\\':
        encoded += "\\\\";
        break;
      case '"':
        encoded += "\\\"";
        break;
      case '\n':
        encoded += "\\n";
        break;
      case '\r':
        encoded += "\\r";
        break;
      case '\t':
        encoded += "\\t";
        break;
      default:
        encoded += character;
        break;
    }
  }
  encoded += '"';
  return encoded;
}

void PrintResult(const event_bus::ReplayResult& result) {
  std::cout
      << "{\n"
      << "  \"status\": "
      << JsonString(event_bus::DeterministicReplayer::StatusName(
             result.status))
      << ",\n"
      << "  \"records\": " << result.records << ",\n"
      << "  \"outputs\": " << result.outputs << ",\n"
      << "  \"first_sequence\": " << result.first_sequence
      << ",\n"
      << "  \"last_sequence\": " << result.last_sequence << ",\n"
      << "  \"truncated\": "
      << (result.truncated ? "true" : "false") << ",\n"
      << "  \"input_hash\": \"0x" << std::hex << result.input_hash
      << std::dec << "\",\n"
      << "  \"output_hash\": \"0x" << std::hex
      << result.output_hash << std::dec << "\",\n"
      << "  \"snapshot_hash\": \"0x" << std::hex
      << result.snapshot_hash << std::dec << "\",\n"
      << "  \"mismatch_kind\": "
      << JsonString(event_bus::DeterministicReplayer::MismatchName(
             result.mismatch_kind))
      << ",\n";

  if (result.mismatch_kind ==
      event_bus::ReplayMismatchKind::kNone) {
    std::cout << "  \"mismatch_sequence\": null,\n"
              << "  \"mismatch_output_index\": null,\n";
  } else {
    std::cout << "  \"mismatch_sequence\": "
              << result.mismatch_sequence << ",\n"
              << "  \"mismatch_output_index\": "
              << (result.mismatch_kind ==
                          event_bus::ReplayMismatchKind::kOutput
                      ? std::to_string(result.mismatch_output_index)
                      : "null")
              << ",\n";
  }
  if (result.error.empty()) {
    std::cout << "  \"error\": null\n";
  } else {
    std::cout << "  \"error\": " << JsonString(result.error) << '\n';
  }
  std::cout << "}\n";
}

}  // namespace

int main(int argc, char** argv) {
  CliOptions options;
  std::string parse_error;
  const ParseStatus parse_status =
      ParseArgs(argc, argv, options, parse_error);
  if (parse_status == ParseStatus::kHelp) {
    PrintUsage(std::cout);
    return 0;
  }
  if (parse_status == ParseStatus::kError) {
    std::cerr << parse_error << '\n';
    PrintUsage(std::cerr);
    return 1;
  }

  std::string open_error;
  std::unique_ptr<event_bus::ShmJournal> journal =
      event_bus::ShmJournal::OpenReadOnly(
          options.journal_name, &open_error);
  if (journal == nullptr) {
    std::cerr << open_error << '\n';
    return 1;
  }

  const auto factory = [](trading::SymbolId symbol_id) {
    return std::make_unique<ReplayBook>(symbol_id);
  };
  event_bus::BookReplayEngine<ReplayBook> primary(factory);
  event_bus::BookReplayEngine<ReplayBook> shadow(factory);
  const event_bus::DeterministicReplayer replayer(
      options.replay);

  // 两个独立订单簿从同一日志起点运行，逐笔比较全部撮合输出。
  const event_bus::ReplayResult result =
      replayer.ReplayShadow(primary, shadow, *journal);
  PrintResult(result);
  return result.ok() ? 0 : 2;
}
