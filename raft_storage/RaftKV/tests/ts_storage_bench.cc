#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "raftkv/common/slice.h"
#include "raftkv/common/status.h"
#include "raftkv/storage/lsm_tree.h"
#include "raftkv/storage/sstable.h"
#include "raftkv/storage/ts_block.h"
#include "raftkv/storage/ts_key_codec.h"
#include "raftkv/storage/version_set.h"

namespace raftkv {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint64_t kDefaultTicks = 50000;
constexpr uint64_t kDefaultSymbols = 16;
constexpr uint64_t kDefaultScans = 200;
constexpr uint64_t kDefaultLsmTicks = 2000;
constexpr uint64_t kDefaultScanFiles = 8;
constexpr uint64_t kDefaultBlockSize = 4096;
// 固定随机种子，保证每个 workload 的数据与乱序序列可复现。
constexpr uint64_t kPrngSeed = 20261225ULL;
// Tick 时间戳基准与最小间隔。
constexpr uint64_t kBaseTsNs = 1700000000000000000ULL;
constexpr uint64_t kTickIntervalNs = 1000000ULL;

// 基准运行参数。
struct BenchOptions {
  uint64_t ticks = kDefaultTicks;
  uint64_t symbols = kDefaultSymbols;
  uint64_t scans = kDefaultScans;
  uint64_t lsm_ticks = kDefaultLsmTicks;
  uint64_t scan_files = kDefaultScanFiles;
  size_t block_size = static_cast<size_t>(kDefaultBlockSize);
};

// 单条待写入的 Tick 记录。
struct BenchRecord {
  TsKey ts_key;
  InternalKey key;
  std::string value;
};

// 压缩对比中的单格式结果。
struct CompressionResult {
  std::string format;
  uint64_t file_bytes = 0;
  uint64_t raw_bytes = 0;
  uint64_t entry_count = 0;
  double write_seconds = 0.0;
};

// 写入延迟/吞吐结果。
struct WriteLatencyResult {
  std::string workload;
  uint64_t ticks = 0;
  double throughput = 0.0;
  double p50_us = 0.0;
  double p99_us = 0.0;
};

// 单类扫描窗口结果。
struct ScanResult {
  std::string window;
  uint64_t scans = 0;
  double qps = 0.0;
  double avg_rows = 0.0;
  double p50_us = 0.0;
  double p99_us = 0.0;
  uint64_t scanned = 0;
  uint64_t key_pruned = 0;
  uint64_t time_pruned = 0;
};

// 临时目录 RAII：析构时自动递归清理。
class TempDir {
 public:
  TempDir() {
    char pattern[] = "/tmp/raftkv-ts-bench-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (created != nullptr) {
      path_ = created;
    }
  }

  ~TempDir() {
    if (!path_.empty()) {
      std::error_code error;
      std::filesystem::remove_all(path_, error);
    }
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  bool ok() const { return !path_.empty(); }
  const std::string& path() const { return path_; }

  std::string Path(const std::string& name) const {
    return path_ + "/" + name;
  }

 private:
  std::string path_;
};

bool FailStatus(const std::string& context, const Status& status) {
  std::cerr << "error: " << context << ": " << status.ToString() << '\n';
  return false;
}

bool FailMessage(const std::string& message) {
  std::cerr << "error: " << message << '\n';
  return false;
}

double SecondsBetween(Clock::time_point begin, Clock::time_point end) {
  const double seconds =
      std::chrono::duration<double>(end - begin).count();
  return seconds > 0.0 ? seconds : 1e-9;
}

double MicrosBetween(Clock::time_point begin, Clock::time_point end) {
  return std::chrono::duration<double, std::micro>(end - begin).count();
}

std::string FormatFixed(double value, int precision) {
  std::ostringstream out;
  out.setf(std::ios::fixed);
  out.precision(precision);
  out << value;
  return out.str();
}

// 已排序样本的分位数（线性插值）。
double PercentileSorted(const std::vector<double>& sorted, double percentile) {
  if (sorted.empty()) {
    return 0.0;
  }
  const double position =
      percentile * static_cast<double>(sorted.size() - 1);
  const size_t low = static_cast<size_t>(position);
  const size_t high =
      std::min(low + 1, sorted.size() - 1);
  const double fraction =
      position - static_cast<double>(low);
  return sorted[low] +
         (sorted[high] - sorted[low]) * fraction;
}

std::string PadRight(const std::string& value, size_t width) {
  if (value.size() >= width) {
    return value;
  }
  return value + std::string(width - value.size(), ' ');
}

// 输出对齐的 ASCII/Markdown 风格表格。
void PrintAsciiTable(
    const std::vector<std::string>& headers,
    const std::vector<std::vector<std::string>>& rows) {
  const size_t columns = headers.size();
  std::vector<size_t> widths(columns, 0);
  for (size_t i = 0; i < columns; ++i) {
    widths[i] = headers[i].size();
  }
  for (const std::vector<std::string>& row : rows) {
    for (size_t i = 0; i < columns && i < row.size(); ++i) {
      widths[i] = std::max(widths[i], row[i].size());
    }
  }

  auto print_row = [&](const std::vector<std::string>& cells) {
    for (size_t i = 0; i < columns; ++i) {
      if (i != 0) {
        std::cout << " | ";
      }
      std::cout << PadRight(i < cells.size() ? cells[i] : "", widths[i]);
    }
    std::cout << '\n';
  };

  print_row(headers);
  for (size_t i = 0; i < columns; ++i) {
    if (i != 0) {
      std::cout << " | ";
    }
    std::cout << std::string(widths[i], '-');
  }
  std::cout << '\n';
  for (const std::vector<std::string>& row : rows) {
    print_row(row);
  }
}

std::string HelpText() {
  std::ostringstream out;
  out << "Usage: ts_storage_bench [options]\n"
      << "Pure storage micro-benchmark for timestamped Tick workloads "
         "(no RPC/Raft/network).\n\n"
      << "Options:\n"
      << "  --ticks=<N>       Total Tick records per workload "
         "(default: 50000)\n"
      << "  --symbols=<S>     Number of symbols "
         "(default: 16)\n"
      << "  --scans=<Q>       Scan iterations per window width "
         "(default: 200)\n"
      << "  --block-size=<B>  SSTable block size in bytes "
         "(default: 4096)\n"
      << "  --lsm-ticks=<M>   Tick records per LSMTree write workload "
         "(default: 2000, capped by --ticks)\n"
      << "  --scan-files=<F>  Number of v2 SSTables for the scan benchmark "
         "(default: 8)\n"
      << "  --help            Print this help and exit\n";
  return out.str();
}

bool ParsePositiveUint64(const std::string& text, uint64_t* out) {
  if (text.empty() || out == nullptr) {
    return false;
  }
  for (char c : text) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  uint64_t value = 0;
  const auto result = std::from_chars(
      text.data(), text.data() + text.size(), value);
  if (result.ec != std::errc() ||
      result.ptr != text.data() + text.size() ||
      value == 0) {
    return false;
  }
  *out = value;
  return true;
}

enum class ParseOutcome {
  kOk,
  kHelp,
  kError,
};

// 手工解析命令行参数；拒绝未知参数与零/负/非数字取值。
ParseOutcome ParseOptions(int argc, char** argv, BenchOptions* options,
                          std::string* error) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help") {
      return ParseOutcome::kHelp;
    }
    if (arg.rfind("--", 0) != 0) {
      *error = "unexpected argument: " + arg;
      return ParseOutcome::kError;
    }
    const size_t separator = arg.find('=');
    if (separator == std::string::npos) {
      *error = "missing value for option: " + arg;
      return ParseOutcome::kError;
    }
    const std::string name = arg.substr(0, separator);
    const std::string value = arg.substr(separator + 1);
    uint64_t parsed = 0;
    if (!ParsePositiveUint64(value, &parsed)) {
      *error = "invalid value for " + name + ": '" + value +
               "' (expected positive integer)";
      return ParseOutcome::kError;
    }

    if (name == "--ticks") {
      options->ticks = parsed;
    } else if (name == "--symbols") {
      if (parsed > std::numeric_limits<uint32_t>::max()) {
        *error = "invalid value for --symbols: out of range";
        return ParseOutcome::kError;
      }
      options->symbols = parsed;
    } else if (name == "--scans") {
      options->scans = parsed;
    } else if (name == "--lsm-ticks") {
      options->lsm_ticks = parsed;
    } else if (name == "--scan-files") {
      if (parsed > std::numeric_limits<uint32_t>::max()) {
        *error = "invalid value for --scan-files: out of range";
        return ParseOutcome::kError;
      }
      options->scan_files = parsed;
    } else if (name == "--block-size") {
      if (parsed > static_cast<uint64_t>(kSSTableMaxBlockSize)) {
        *error = "invalid value for --block-size: exceeds max block size " +
                 std::to_string(kSSTableMaxBlockSize);
        return ParseOutcome::kError;
      }
      options->block_size = static_cast<size_t>(parsed);
    } else {
      *error = "unknown option: " + name;
      return ParseOutcome::kError;
    }
  }
  return ParseOutcome::kOk;
}

// 构造确定性的多标的交错 Tick 流，并按 (symbol, ts, seq) 升序排序。
std::vector<BenchRecord> GenerateTicks(uint64_t ticks, uint32_t symbols) {
  std::vector<BenchRecord> records;
  records.reserve(static_cast<size_t>(ticks));
  std::mt19937_64 rng(kPrngSeed);
  std::vector<double> last_price(symbols, 0.0);

  for (uint64_t i = 0; i < ticks; ++i) {
    const uint32_t symbol = static_cast<uint32_t>(i % symbols);
    const uint64_t time_index = i / symbols;
    if (last_price[symbol] <= 0.0) {
      last_price[symbol] = 10.0 + static_cast<double>(symbol) * 0.5;
    }
    // 小幅随机游走，模拟真实价格波动以检验 Gorilla 压缩。
    const double step =
        (static_cast<double>(rng() % 2001) - 1000.0) / 100000.0;
    double price = last_price[symbol] + step;
    if (price < 0.01) {
      price = 0.01;
    }
    last_price[symbol] = price;

    TickValue tick;
    tick.price = price;
    tick.bid = price - 0.005;
    tick.ask = price + 0.005;
    tick.volume = static_cast<int64_t>(100 + (rng() % 900));

    TsKey ts_key;
    ts_key.symbol_id = symbol;
    ts_key.bucket_ts_ns =
        kBaseTsNs + time_index * kTickIntervalNs;
    ts_key.seq = i + 1;

    BenchRecord record;
    record.ts_key = ts_key;
    record.key.user_key = EncodeTsKey(ts_key);
    record.key.sequence = i + 1;
    record.key.type = ValueType::kValue;
    record.value = EncodeTickValue(tick);
    records.push_back(std::move(record));
  }

  std::sort(records.begin(), records.end(),
            [](const BenchRecord& lhs, const BenchRecord& rhs) {
              return CompareInternalKeys(lhs.key, rhs.key) < 0;
            });
  return records;
}

// 通过 SSTableBuilder 直接写出单个 SSTable 并计时。
bool BuildSSTableFromRecords(
    const std::string& path,
    const SSTableBuilderOptions& builder_options,
    const std::vector<BenchRecord>& records, double* seconds_out) {
  const Clock::time_point start = Clock::now();
  Status status;
  {
    SSTableBuilder builder(path, builder_options);
    for (const BenchRecord& record : records) {
      status = builder.Add(record.key, Slice(record.value));
      if (!status.ok()) {
        return FailStatus("SSTableBuilder::Add", status);
      }
    }
    status = builder.Finish();
    if (!status.ok()) {
      return FailStatus("SSTableBuilder::Finish", status);
    }
  }
  *seconds_out = SecondsBetween(start, Clock::now());
  return true;
}

bool FileSizeBytes(const std::string& path, uint64_t* size_out) {
  std::error_code error;
  const uintmax_t size = std::filesystem::file_size(path, error);
  if (error) {
    return FailMessage("stat " + path + ": " + error.message());
  }
  *size_out = static_cast<uint64_t>(size);
  return true;
}

// 工作负载 a：顺序 Tick 写入与三种 SSTable 格式的压缩率对比。
bool RunCompressionWorkload(
    const BenchOptions& options, const TempDir& temp,
    const std::vector<BenchRecord>& records,
    std::vector<CompressionResult>* results) {
  struct FormatSpec {
    const char* name;
    uint32_t format_version;
    BlockCompressionType compression;
    bool enable_ts_columnar;
  };
  const std::array<FormatSpec, 3> formats = {{
      {"v1_none", 1, BlockCompressionType::kNone, false},
      {"v2_lz4", 2, BlockCompressionType::kMiniLz4, false},
      {"v2_columnar", 2, BlockCompressionType::kMiniLz4, true},
  }};

  uint64_t raw_bytes = 0;
  for (const BenchRecord& record : records) {
    raw_bytes += static_cast<uint64_t>(record.key.user_key.size());
    raw_bytes += static_cast<uint64_t>(record.value.size());
  }

  results->clear();
  results->reserve(formats.size());
  for (const FormatSpec& spec : formats) {
    SSTableBuilderOptions builder_options;
    builder_options.enable_bloom_filter = true;
    builder_options.block_size = options.block_size;
    builder_options.format_version = spec.format_version;
    builder_options.compression = spec.compression;
    builder_options.enable_ts_columnar = spec.enable_ts_columnar;
    builder_options.ts_key_prefix = std::string(kDefaultTsKeyPrefix);

    const std::string path =
        temp.Path(std::string("compress-") + spec.name + ".sst");
    double seconds = 0.0;
    if (!BuildSSTableFromRecords(path, builder_options, records, &seconds)) {
      return false;
    }

    std::unique_ptr<SSTableReader> reader;
    Status status = SSTableReader::Open(path, nullptr, &reader);
    if (!status.ok()) {
      return FailStatus("SSTableReader::Open", status);
    }
    const uint64_t entry_count = reader->EntryCount();
    if (entry_count != static_cast<uint64_t>(records.size())) {
      return FailMessage(
          std::string("entry count mismatch for ") + spec.name +
          ": expected " + std::to_string(records.size()) + ", got " +
          std::to_string(entry_count));
    }
    reader.reset();

    CompressionResult result;
    result.format = spec.name;
    if (!FileSizeBytes(path, &result.file_bytes)) {
      return false;
    }
    result.raw_bytes = raw_bytes;
    result.entry_count = entry_count;
    result.write_seconds = seconds;
    results->push_back(std::move(result));
  }
  return true;
}

// 通过 LSMTree 写入一段 Tick 流并统计 Put 吞吐与延迟。
bool RunLSMWriteStream(
    const std::string& db_path, const std::string& checkpoint_path,
    const std::vector<BenchRecord>& stream,
    const std::string& workload_name, size_t block_size,
    WriteLatencyResult* result) {
  LSMTOptions lsm_options;
  lsm_options.sstable_format_version = 2;
  lsm_options.memtable_size_limit = 256U * 1024U;
  lsm_options.sstable_block_size = block_size;

  std::unique_ptr<LSMTree> tree;
  Status status = LSMTree::Open(db_path, lsm_options, &tree);
  if (!status.ok()) {
    return FailStatus("LSMTree::Open", status);
  }

  std::vector<double> latencies;
  latencies.reserve(stream.size());
  const Clock::time_point total_start = Clock::now();
  for (const BenchRecord& record : stream) {
    const Clock::time_point op_start = Clock::now();
    status = tree->Put(record.key.user_key, record.value);
    const Clock::time_point op_end = Clock::now();
    if (!status.ok()) {
      return FailStatus("LSMTree::Put", status);
    }
    latencies.push_back(MicrosBetween(op_start, op_end));
  }
  const Clock::time_point total_end = Clock::now();

  // 显式 checkpoint 触发 memtable 落盘，保证写入链路完整执行。
  status = tree->CreateCheckpoint(checkpoint_path);
  if (!status.ok()) {
    return FailStatus("LSMTree::CreateCheckpoint", status);
  }

  std::sort(latencies.begin(), latencies.end());
  result->workload = workload_name;
  result->ticks = static_cast<uint64_t>(stream.size());
  result->throughput =
      static_cast<double>(stream.size()) /
      SecondsBetween(total_start, total_end);
  result->p50_us = PercentileSorted(latencies, 0.50);
  result->p99_us = PercentileSorted(latencies, 0.99);
  return true;
}

// 工作负载 b：顺序与乱序 Tick 流经 LSMTree::Put 写入。
bool RunLSMWriteWorkload(
    const BenchOptions& options, const TempDir& temp,
    std::vector<WriteLatencyResult>* results) {
  const uint64_t effective_ticks =
      std::min(options.lsm_ticks, options.ticks);
  const std::vector<BenchRecord> sequential =
      GenerateTicks(effective_ticks,
                    static_cast<uint32_t>(options.symbols));
  std::vector<BenchRecord> shuffled = sequential;
  // 固定种子 Fisher-Yates 洗牌，构造确定性乱序写入流。
  std::mt19937_64 rng(kPrngSeed ^ 0x9E3779B97F4A7C15ULL);
  for (size_t i = shuffled.size(); i > 1; --i) {
    const size_t j = static_cast<size_t>(rng() % i);
    std::swap(shuffled[i - 1], shuffled[j]);
  }

  results->clear();
  WriteLatencyResult sequential_result;
  if (!RunLSMWriteStream(
          temp.Path("lsm-seq-db"), temp.Path("lsm-seq-cp"),
          sequential, "sequential", options.block_size,
          &sequential_result)) {
    return false;
  }
  results->push_back(std::move(sequential_result));

  WriteLatencyResult random_result;
  if (!RunLSMWriteStream(
          temp.Path("lsm-ooo-db"), temp.Path("lsm-ooo-cp"),
          shuffled, "out_of_order", options.block_size,
          &random_result)) {
    return false;
  }
  results->push_back(std::move(random_result));
  return true;
}

uint64_t GroupFileCount(uint64_t scan_files, uint32_t sym_groups,
                        uint32_t group) {
  if (group >= scan_files) {
    return 0;
  }
  return (scan_files - group + sym_groups - 1) / sym_groups;
}

// 用 SSTableBuilder + VersionSet 直接铺设多文件 v2 LSMTree，供扫描剪枝验证。
bool BuildScanLSMTree(
    const std::string& db_path, const BenchOptions& options,
    const std::vector<BenchRecord>& sorted_records,
    uint64_t* min_ts_out, uint64_t* max_ts_out) {
  if (sorted_records.empty()) {
    return FailMessage("scan dataset is empty");
  }
  const uint32_t symbols = static_cast<uint32_t>(options.symbols);
  const uint64_t scan_files = options.scan_files;

  uint64_t min_ts = std::numeric_limits<uint64_t>::max();
  uint64_t max_ts = 0;
  uint64_t max_sequence = 0;
  for (const BenchRecord& record : sorted_records) {
    min_ts = std::min(min_ts, record.ts_key.bucket_ts_ns);
    max_ts = std::max(max_ts, record.ts_key.bucket_ts_ns);
    max_sequence = std::max(max_sequence, record.key.sequence);
  }
  *min_ts_out = min_ts;
  *max_ts_out = max_ts;

  const uint32_t sym_groups =
      (symbols >= 2 && scan_files >= 2) ? 2U : 1U;
  const uint32_t symbol_split = symbols / 2;
  const uint64_t total_slots =
      (max_ts - min_ts) / kTickIntervalNs + 1;

  // 按 (symbol 分组, 时间窗) 将记录分桶到各 SSTable。
  std::vector<std::vector<const BenchRecord*>> buckets(
      static_cast<size_t>(scan_files));
  for (const BenchRecord& record : sorted_records) {
    uint32_t group = 0;
    if (sym_groups == 2 && record.ts_key.symbol_id >= symbol_split) {
      group = 1;
    }
    const uint64_t windows_in_group =
        GroupFileCount(scan_files, sym_groups, group);
    const uint64_t slot =
        (record.ts_key.bucket_ts_ns - min_ts) / kTickIntervalNs;
    uint64_t window =
        (windows_in_group == 0)
            ? 0
            : (slot * windows_in_group) / total_slots;
    if (window >= windows_in_group) {
      window = windows_in_group - 1;
    }
    const size_t file_index =
        static_cast<size_t>(group + window * sym_groups);
    buckets[file_index].push_back(&record);
  }

  VersionSetOptions version_options;
  version_options.sstable_options.format_version = 2;
  version_options.sstable_options.compression =
      BlockCompressionType::kMiniLz4;
  version_options.sstable_options.enable_ts_columnar = true;
  version_options.sstable_options.block_size = options.block_size;
  version_options.sstable_options.enable_bloom_filter = true;
  version_options.sstable_options.ts_key_prefix =
      std::string(kDefaultTsKeyPrefix);

  std::unique_ptr<VersionSet> versions;
  Status status = VersionSet::Open(db_path, version_options, &versions);
  if (!status.ok()) {
    return FailStatus("VersionSet::Open", status);
  }

  VersionEdit edit;
  for (size_t file_index = 0; file_index < buckets.size(); ++file_index) {
    const std::vector<const BenchRecord*>& bucket = buckets[file_index];
    if (bucket.empty()) {
      continue;
    }
    uint64_t file_number = 0;
    status = versions->NewFileNumber(&file_number);
    if (!status.ok()) {
      return FailStatus("VersionSet::NewFileNumber", status);
    }
    const std::string path = versions->TableFileName(file_number);
    SSTableBuilder builder(path, version_options.sstable_options);
    for (const BenchRecord* record : bucket) {
      status = builder.Add(record->key, Slice(record->value));
      if (!status.ok()) {
        return FailStatus("scan SSTableBuilder::Add", status);
      }
    }
    status = builder.Finish();
    if (!status.ok()) {
      return FailStatus("scan SSTableBuilder::Finish", status);
    }

    std::unique_ptr<SSTableReader> reader;
    status = SSTableReader::Open(path, nullptr, &reader);
    if (!status.ok()) {
      return FailStatus("scan SSTableReader::Open", status);
    }
    const SSTableTimeMeta& time_meta = reader->time_meta();
    if (!time_meta.has_time_meta) {
      return FailMessage("scan sstable is missing time metadata");
    }
    reader.reset();

    FileMetaData metadata;
    metadata.file_number = file_number;
    if (!FileSizeBytes(path, &metadata.file_size)) {
      return false;
    }
    metadata.smallest_key = bucket.front()->key.user_key;
    metadata.largest_key = bucket.back()->key.user_key;
    metadata.has_time_meta = time_meta.has_time_meta;
    metadata.min_ts_ns = time_meta.min_ts_ns;
    metadata.max_ts_ns = time_meta.max_ts_ns;
    metadata.min_symbol = time_meta.min_symbol;
    metadata.max_symbol = time_meta.max_symbol;
    metadata.tier = time_meta.tier;
    edit.added_files.push_back(
        FileAddition{0, std::move(metadata)});
  }

  edit.has_last_sequence = true;
  edit.last_sequence = max_sequence;
  status = versions->LogAndApply(std::move(edit));
  if (!status.ok()) {
    return FailStatus("VersionSet::LogAndApply", status);
  }
  versions.reset();
  return true;
}

bool OpenScanLSMTree(const std::string& db_path, size_t block_size,
                     std::unique_ptr<LSMTree>* tree) {
  LSMTOptions lsm_options;
  lsm_options.sstable_format_version = 2;
  lsm_options.memtable_size_limit = 256U * 1024U;
  lsm_options.sstable_block_size = block_size;
  Status status = LSMTree::Open(db_path, lsm_options, tree);
  if (!status.ok()) {
    return FailStatus("LSMTree::Open scan tree", status);
  }
  return true;
}

// 对指定扫描窗口重复执行 Scan 并统计 QPS、延迟与剪枝计数。
bool RunScanWindow(
    LSMTree* tree, const std::string& window_name,
    const std::string& start_key, const std::string& end_key,
    size_t limit, uint64_t scans, ScanResult* result) {
  std::vector<double> latencies;
  latencies.reserve(static_cast<size_t>(scans));
  uint64_t total_rows = 0;
  uint64_t scanned_total = 0;
  uint64_t key_pruned_total = 0;
  uint64_t time_pruned_total = 0;

  const Clock::time_point total_start = Clock::now();
  for (uint64_t i = 0; i < scans; ++i) {
    const LSMTreeReadStats before = tree->ReadStats();
    std::vector<std::pair<std::string, std::string>> rows;
    const Clock::time_point op_start = Clock::now();
    const Status status =
        tree->Scan(start_key, end_key, limit, &rows);
    const Clock::time_point op_end = Clock::now();
    if (!status.ok()) {
      return FailStatus("LSMTree::Scan", status);
    }
    const LSMTreeReadStats after = tree->ReadStats();
    scanned_total += after.files_scanned - before.files_scanned;
    key_pruned_total +=
        after.files_pruned_by_key - before.files_pruned_by_key;
    time_pruned_total +=
        after.files_pruned_by_time - before.files_pruned_by_time;
    total_rows += static_cast<uint64_t>(rows.size());
    latencies.push_back(MicrosBetween(op_start, op_end));
  }
  const Clock::time_point total_end = Clock::now();

  std::sort(latencies.begin(), latencies.end());
  result->window = window_name;
  result->scans = scans;
  result->qps =
      static_cast<double>(scans) / SecondsBetween(total_start, total_end);
  result->avg_rows =
      scans == 0
          ? 0.0
          : static_cast<double>(total_rows) / static_cast<double>(scans);
  result->p50_us = PercentileSorted(latencies, 0.50);
  result->p99_us = PercentileSorted(latencies, 0.99);
  result->scanned = scanned_total;
  result->key_pruned = key_pruned_total;
  result->time_pruned = time_pruned_total;
  return true;
}

// 工作负载 c：窄（单标的时间窗）与宽（全标的全时间范围）Scan 基准。
bool RunScanWorkload(
    const BenchOptions& options, const TempDir& temp,
    const std::vector<BenchRecord>& records,
    std::vector<ScanResult>* results) {
  const std::string db_path = temp.Path("scan-db");
  uint64_t min_ts = 0;
  uint64_t max_ts = 0;
  if (!BuildScanLSMTree(db_path, options, records, &min_ts, &max_ts)) {
    return false;
  }

  std::unique_ptr<LSMTree> tree;
  if (!OpenScanLSMTree(db_path, options.block_size, &tree)) {
    return false;
  }

  const uint64_t span = (max_ts > min_ts) ? (max_ts - min_ts) : 1;
  // 将窄窗口放在时间轴后段：更早的时间窗文件命中时间剪枝，
  // 其它标的文件命中 Key 剪枝，同时仍覆盖约 1/8 的时间范围。
  uint64_t narrow_start_ts = min_ts + (span * 3) / 4;
  if (max_ts > min_ts) {
    narrow_start_ts += kTickIntervalNs;
    if (narrow_start_ts > max_ts) {
      narrow_start_ts = max_ts;
    }
  }
  uint64_t narrow_end_ts = narrow_start_ts + span / 8;
  if (narrow_end_ts <= narrow_start_ts) {
    narrow_end_ts = narrow_start_ts + 1;
  }
  const uint32_t query_symbol = 0;
  const std::string narrow_start =
      EncodeTsKey(TsKey{query_symbol, narrow_start_ts, 0});
  std::string narrow_end =
      EncodeTsKey(TsKey{query_symbol, narrow_end_ts, 0});
  narrow_end.resize(kDefaultTsKeyPrefix.size() + 12);

  const std::string wide_start = EncodeTsKey(TsKey{0, 0, 0});
  std::string wide_end;
  const uint32_t symbols = static_cast<uint32_t>(options.symbols);
  if (!EncodeTsSymbolUpperBound(
          Slice(kDefaultTsKeyPrefix), symbols - 1, &wide_end)) {
    return FailMessage("failed to encode cross-symbol upper bound");
  }

  const size_t limit = records.size();
  results->clear();
  ScanResult narrow_result;
  if (!RunScanWindow(tree.get(), "narrow", narrow_start, narrow_end,
                     limit, options.scans, &narrow_result)) {
    return false;
  }
  results->push_back(std::move(narrow_result));

  ScanResult wide_result;
  if (!RunScanWindow(tree.get(), "wide", wide_start, wide_end,
                     limit, options.scans, &wide_result)) {
    return false;
  }
  results->push_back(std::move(wide_result));
  return true;
}

bool RunBenchmark(const BenchOptions& options, const TempDir& temp) {
  std::cout << "=== RaftKV TS Storage Micro-Benchmark ===\n"
            << "scope: storage-only (no RPC/Raft/network), C++17\n"
            << "config: ticks=" << options.ticks
            << " symbols=" << options.symbols
            << " scans=" << options.scans
            << " lsm_ticks=" << options.lsm_ticks
            << " scan_files=" << options.scan_files
            << " block_size=" << options.block_size << "\n\n";

  const std::vector<BenchRecord> records = GenerateTicks(
      options.ticks, static_cast<uint32_t>(options.symbols));

  // 1) 压缩率与顺序 SSTable 写入吞吐。
  std::vector<CompressionResult> compression_results;
  if (!RunCompressionWorkload(
          options, temp, records, &compression_results)) {
    return false;
  }
  const uint64_t raw_bytes = compression_results[0].raw_bytes;
  const uint64_t v1_bytes = compression_results[0].file_bytes;

  std::cout << "[1] Sequential Tick SSTable Write & Compression "
               "(format/block=" << options.block_size << ")\n";
  {
    std::vector<std::vector<std::string>> rows;
    for (const CompressionResult& result : compression_results) {
      const double bytes_per_tick =
          result.entry_count == 0
              ? 0.0
              : static_cast<double>(result.file_bytes) /
                    static_cast<double>(result.entry_count);
      const double vs_raw =
          result.file_bytes == 0
              ? 0.0
              : static_cast<double>(raw_bytes) /
                    static_cast<double>(result.file_bytes);
      const double vs_v1 =
          result.file_bytes == 0
              ? 0.0
              : static_cast<double>(v1_bytes) /
                    static_cast<double>(result.file_bytes);
      const double ticks_per_sec =
          static_cast<double>(result.entry_count) / result.write_seconds;
      rows.push_back({
          result.format,
          std::to_string(result.file_bytes),
          FormatFixed(bytes_per_tick, 2),
          FormatFixed(vs_raw, 3) + "x",
          FormatFixed(vs_v1, 3) + "x",
          FormatFixed(ticks_per_sec, 0),
      });
    }
    PrintAsciiTable(
        {"format", "file_bytes", "bytes/tick", "vs_raw", "vs_v1",
         "write_ticks/s"},
        rows);
  }
  std::cout << "raw key+value bytes: " << raw_bytes
            << " (ratio = reference_bytes / file_bytes, higher = more "
               "compact)\n\n";

  // 2) LSMTree 顺序与乱序写入吞吐及延迟。
  std::vector<WriteLatencyResult> write_results;
  if (!RunLSMWriteWorkload(options, temp, &write_results)) {
    return false;
  }
  std::cout << "[2] LSMTree Tick Write Latency "
               "(sstable_format=2, memtable_limit=256KB)\n";
  {
    std::vector<std::vector<std::string>> rows;
    for (const WriteLatencyResult& result : write_results) {
      rows.push_back({
          result.workload,
          std::to_string(result.ticks),
          FormatFixed(result.throughput, 0),
          FormatFixed(result.p50_us, 3),
          FormatFixed(result.p99_us, 3),
      });
    }
    PrintAsciiTable(
        {"workload", "ticks", "throughput(ticks/s)", "p50(us)",
         "p99(us)"},
        rows);
  }
  std::cout << "note: LSMTree::Put fsyncs WAL per call; lsm_ticks capped "
               "by ticks\n\n";

  // 3) 窄/宽时间窗 Scan QPS、延迟与文件剪枝统计。
  std::vector<ScanResult> scan_results;
  if (!RunScanWorkload(options, temp, records, &scan_results)) {
    return false;
  }
  std::cout << "[3] LSMTree Scan Pruning "
               "(v2 columnar+MiniLz4, scan_files="
            << options.scan_files << ")\n";
  {
    std::vector<std::vector<std::string>> rows;
    for (const ScanResult& result : scan_results) {
      rows.push_back({
          result.window,
          std::to_string(result.scans),
          FormatFixed(result.qps, 2),
          FormatFixed(result.avg_rows, 2),
          FormatFixed(result.p50_us, 3),
          FormatFixed(result.p99_us, 3),
          std::to_string(result.scanned),
          std::to_string(result.key_pruned),
          std::to_string(result.time_pruned),
      });
    }
    PrintAsciiTable(
        {"window", "scans", "qps", "avg_rows", "p50(us)", "p99(us)",
         "scanned", "key_pruned", "time_pruned"},
        rows);
  }
  std::cout << "note: pruning counters are totals across all scan "
               "iterations in each window\n";
  return true;
}

}  // namespace
}  // namespace raftkv

int main(int argc, char** argv) {
  raftkv::BenchOptions options;
  std::string error;
  const raftkv::ParseOutcome outcome =
      raftkv::ParseOptions(argc, argv, &options, &error);
  if (outcome == raftkv::ParseOutcome::kHelp) {
    std::cout << raftkv::HelpText();
    return 0;
  }
  if (outcome == raftkv::ParseOutcome::kError) {
    std::cerr << "error: " << error << '\n' << raftkv::HelpText();
    return 1;
  }

  try {
    raftkv::TempDir temp;
    if (!temp.ok()) {
      std::cerr << "error: failed to create temporary directory\n";
      return 1;
    }
    if (!raftkv::RunBenchmark(options, temp)) {
      return 1;
    }
  } catch (const std::exception& exception) {
    std::cerr << "error: benchmark failed: " << exception.what() << '\n';
    return 1;
  }
  return 0;
}
