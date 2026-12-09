#include "feedhub/recovery/recovery_manager.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "trading_common/events.h"

namespace feedhub {

namespace {

constexpr std::size_t kSequenceWidth = 20;

[[nodiscard]] bool FormatFixed(
    trading::SeqNum value,
    std::size_t width,
    std::string* output) {
  std::array<char, 20> buffer{};
  const auto [end, error] =
      std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  if (error != std::errc{}) {
    return false;
  }
  const std::size_t digits =
      static_cast<std::size_t>(end - buffer.data());
  if (digits > width) {
    return false;
  }
  output->assign(width - digits, '0');
  output->append(buffer.data(), digits);
  return true;
}

[[nodiscard]] std::string JournalPrefix(
    trading::SymbolId symbol_id) {
  return "mc/wal/" + std::to_string(symbol_id) + "/";
}

[[nodiscard]] bool PrefixEnd(
    std::string_view prefix,
    std::string* output) {
  if (prefix.empty()) {
    return false;
  }
  std::string value(prefix);
  for (std::size_t index = value.size(); index > 0; --index) {
    const auto byte = static_cast<unsigned char>(value[index - 1]);
    if (byte == 0xff) {
      continue;
    }
    value[index - 1] = static_cast<char>(byte + 1);
    value.resize(index);
    *output = std::move(value);
    return true;
  }
  return false;
}

[[nodiscard]] std::optional<std::string> SequenceKey(
    std::string_view prefix,
    trading::SeqNum seq_num) {
  std::string sequence;
  if (!FormatFixed(seq_num, kSequenceWidth, &sequence)) {
    return std::nullopt;
  }
  return std::string(prefix) + sequence;
}

// 将闭区间上界转换为半开扫描终点。
[[nodiscard]] std::optional<std::pair<std::string, std::string>>
WalRangeKeys(
    trading::SymbolId symbol_id,
    trading::SeqNum start_seq,
    trading::SeqNum end_seq) {
  const std::string prefix = JournalPrefix(symbol_id);
  std::optional<std::string> start_key =
      SequenceKey(prefix, start_seq);
  if (!start_key.has_value()) {
    return std::nullopt;
  }

  if (end_seq != std::numeric_limits<trading::SeqNum>::max()) {
    std::optional<std::string> end_key =
        SequenceKey(prefix, end_seq + 1);
    if (!end_key.has_value()) {
      return std::nullopt;
    }
    return std::pair{
        std::move(*start_key), std::move(*end_key)};
  }

  std::string end_key;
  if (!PrefixEnd(prefix, &end_key)) {
    return std::nullopt;
  }
  return std::pair{
      std::move(*start_key), std::move(end_key)};
}

[[nodiscard]] bool ParseSequenceKey(
    std::string_view key,
    std::string_view prefix,
    trading::SeqNum* seq_num) {
  if (!key.starts_with(prefix) ||
      key.size() != prefix.size() + kSequenceWidth) {
    return false;
  }
  const std::string_view digits = key.substr(prefix.size());
  trading::SeqNum parsed = 0;
  const auto [end, error] = std::from_chars(
      digits.data(), digits.data() + digits.size(), parsed);
  if (error != std::errc{} ||
      end != digits.data() + digits.size()) {
    return false;
  }
  *seq_num = parsed;
  return true;
}

[[nodiscard]] bool DecodeJournalEntry(
    const MarketKvEntry& entry,
    std::string_view prefix,
    trading::SymbolId symbol_id,
    trading::SeqNum start_seq,
    trading::SeqNum end_seq,
    matchcore::JournalEntry* journal_entry) {
  if (entry.value.size() != sizeof(trading::OrderCommand)) {
    return false;
  }

  trading::SeqNum key_seq = 0;
  if (!ParseSequenceKey(entry.key, prefix, &key_seq) ||
      key_seq < start_seq || key_seq > end_seq) {
    return false;
  }

  trading::OrderCommand command;
  std::memcpy(&command, entry.value.data(), sizeof(command));
  if (command.symbol_id != symbol_id) {
    return false;
  }

  matchcore::JournalEntry decoded{
      .seq_num = key_seq,
      .command = std::vector<std::byte>(
          entry.value.size(), std::byte{0}),
  };
  std::memcpy(
      decoded.command.data(), entry.value.data(), entry.value.size());
  *journal_entry = std::move(decoded);
  return true;
}

[[nodiscard]] RecoveryStatus LoadWalRange(
    MarketKvClient& client,
    trading::SymbolId symbol_id,
    trading::SeqNum start_seq,
    trading::SeqNum end_seq,
    std::vector<matchcore::JournalEntry>* journal) {
  const std::optional<std::pair<std::string, std::string>> keys =
      WalRangeKeys(symbol_id, start_seq, end_seq);
  if (!keys.has_value()) {
    return RecoveryStatus::kInvalidRequest;
  }

  std::vector<MarketKvEntry> entries;
  if (!client.Scan(keys->first, keys->second, &entries)) {
    return RecoveryStatus::kError;
  }
  std::sort(
      entries.begin(), entries.end(),
      [](const MarketKvEntry& lhs, const MarketKvEntry& rhs) {
        return lhs.key < rhs.key;
      });

  const std::string prefix = JournalPrefix(symbol_id);
  std::vector<matchcore::JournalEntry> loaded;
  loaded.reserve(entries.size());
  std::unordered_set<trading::SeqNum> sequence_numbers;
  for (const MarketKvEntry& entry : entries) {
    matchcore::JournalEntry decoded;
    if (!DecodeJournalEntry(
            entry, prefix, symbol_id, start_seq, end_seq, &decoded) ||
        !sequence_numbers.insert(decoded.seq_num).second) {
      return RecoveryStatus::kError;
    }
    loaded.push_back(std::move(decoded));
  }

  *journal = std::move(loaded);
  return RecoveryStatus::kOk;
}

class SnapshotKvClientAdapter final
    : public matchcore::SnapshotKvClient {
 public:
  SnapshotKvClientAdapter(
      MarketKvClient& client,
      std::string wal_scan_end)
      : client_(client),
        wal_scan_end_(std::move(wal_scan_end)) {}

  matchcore::SnapshotKvGetStatus Get(
      std::string_view key,
      std::string* value) override {
    switch (client_.Get(key, value)) {
      case MarketKvGetStatus::kOk:
        return matchcore::SnapshotKvGetStatus::kOk;
      case MarketKvGetStatus::kNotFound:
        return matchcore::SnapshotKvGetStatus::kNotFound;
      case MarketKvGetStatus::kError:
        return matchcore::SnapshotKvGetStatus::kError;
    }
    return matchcore::SnapshotKvGetStatus::kError;
  }

  bool Apply(
      std::span<const matchcore::SnapshotKvMutation>) override {
    return false;
  }

  bool Scan(
      std::string_view start_key,
      std::string_view end_key,
      std::vector<matchcore::SnapshotKvEntry>* entries) override {
    if (entries == nullptr) {
      return false;
    }

    std::string effective_end(end_key);
    if (start_key.starts_with("mc/wal/") &&
        wal_scan_end_ < effective_end) {
      effective_end = wal_scan_end_;
    }
    if (start_key >= effective_end) {
      entries->clear();
      return true;
    }

    std::vector<MarketKvEntry> loaded;
    if (!client_.Scan(start_key, effective_end, &loaded)) {
      return false;
    }
    std::vector<matchcore::SnapshotKvEntry> converted;
    converted.reserve(loaded.size());
    for (MarketKvEntry& entry : loaded) {
      converted.push_back({
          .key = std::move(entry.key),
          .value = std::move(entry.value),
      });
    }
    *entries = std::move(converted);
    return true;
  }

 private:
  MarketKvClient& client_;
  std::string wal_scan_end_;
};

[[nodiscard]] RecoveryStatus LoadBookRecovery(
    MarketKvClient& client,
    trading::SymbolId symbol_id,
    trading::SeqNum resume_seq,
    BookRecoveryResult* result) {
  const std::optional<std::pair<std::string, std::string>> wal_keys =
      WalRangeKeys(symbol_id, resume_seq, resume_seq);
  if (!wal_keys.has_value()) {
    return RecoveryStatus::kInvalidRequest;
  }

  SnapshotKvClientAdapter adapter{
      client, std::move(wal_keys->second)};
  matchcore::KvSnapshotStore snapshot_store{adapter};

  matchcore::SnapshotMetadata snapshot;
  std::vector<matchcore::OrderSnapshot> orders;
  std::vector<matchcore::JournalEntry> journal;
  if (!snapshot_store.LoadLatest(
          symbol_id, &snapshot, &orders, &journal)) {
    return RecoveryStatus::kError;
  }
  if (snapshot.latest_snap_id == 0) {
    return RecoveryStatus::kNotFound;
  }

  std::vector<matchcore::JournalEntry> filtered;
  filtered.reserve(journal.size());
  std::unordered_set<trading::SeqNum> sequence_numbers;
  for (matchcore::JournalEntry& entry : journal) {
    if (entry.seq_num > resume_seq) {
      break;
    }
    trading::OrderCommand command;
    if (entry.seq_num <= snapshot.last_seq_num ||
        entry.command.size() != sizeof(command) ||
        !sequence_numbers.insert(entry.seq_num).second) {
      return RecoveryStatus::kError;
    }
    std::memcpy(&command, entry.command.data(), sizeof(command));
    if (command.symbol_id != symbol_id) {
      return RecoveryStatus::kError;
    }
    filtered.push_back(std::move(entry));
  }

  BookRecoveryResult loaded;
  loaded.status = RecoveryStatus::kOk;
  loaded.snapshot = snapshot;
  loaded.orders = std::move(orders);
  loaded.journal = std::move(filtered);
  *result = std::move(loaded);
  return RecoveryStatus::kOk;
}

[[nodiscard]] std::future<BookRecoveryResult>
ReadyBookResult(RecoveryStatus status) {
  std::promise<BookRecoveryResult> promise;
  BookRecoveryResult result;
  result.status = status;
  promise.set_value(std::move(result));
  return promise.get_future();
}

[[nodiscard]] std::future<WalRangeResult>
ReadyWalResult(RecoveryStatus status) {
  std::promise<WalRangeResult> promise;
  WalRangeResult result;
  result.status = status;
  promise.set_value(std::move(result));
  return promise.get_future();
}

}  // namespace

RecoveryManager::RecoveryManager(MarketKvClient& client)
    : client_(client),
      worker_([this](std::stop_token stop_token) {
        Run(stop_token);
      }) {}

RecoveryManager::~RecoveryManager() {
  worker_.request_stop();
  wake_.notify_all();
}

std::future<BookRecoveryResult>
RecoveryManager::RequestBookRecovery(
    trading::SymbolId symbol_id,
    trading::SeqNum resume_seq) {
  if (symbol_id == 0 || resume_seq == 0) {
    return ReadyBookResult(RecoveryStatus::kInvalidRequest);
  }

  auto promise = std::make_shared<std::promise<BookRecoveryResult>>();
  std::future<BookRecoveryResult> future = promise->get_future();
  Enqueue(
      [this,
       promise,
       symbol_id,
       resume_seq]() mutable {
        BookRecoveryResult result;
        try {
          result.status = LoadBookRecovery(
              client_, symbol_id, resume_seq, &result);
        } catch (...) {
          result = {};
        }
        promise->set_value(std::move(result));
      });
  return future;
}

std::future<WalRangeResult>
RecoveryManager::RequestWalRange(
    trading::SymbolId symbol_id,
    trading::SeqNum start_seq,
    trading::SeqNum end_seq) {
  if (symbol_id == 0 || start_seq == 0 || end_seq < start_seq) {
    return ReadyWalResult(RecoveryStatus::kInvalidRequest);
  }

  auto promise = std::make_shared<std::promise<WalRangeResult>>();
  std::future<WalRangeResult> future = promise->get_future();
  Enqueue(
      [this,
       promise,
       symbol_id,
       start_seq,
       end_seq]() mutable {
        WalRangeResult result;
        try {
          result.status = LoadWalRange(
              client_, symbol_id, start_seq, end_seq,
              &result.journal);
        } catch (...) {
          result = {};
        }
        promise->set_value(std::move(result));
      });
  return future;
}

void RecoveryManager::Run(std::stop_token stop_token) {
  while (true) {
    std::function<void()> task;
    {
      std::unique_lock lock{mutex_};
      wake_.wait(lock, [this, &stop_token] {
        return stop_token.stop_requested() || !tasks_.empty();
      });
      if (tasks_.empty()) {
        return;
      }
      task = std::move(tasks_.front());
      tasks_.pop_front();
    }
    task();
  }
}

void RecoveryManager::Enqueue(std::function<void()> task) {
  {
    std::lock_guard lock{mutex_};
    tasks_.push_back(std::move(task));
  }
  wake_.notify_one();
}

}  // namespace feedhub
