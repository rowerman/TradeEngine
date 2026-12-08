#include "matchcore/persist/kv_snapshot_store.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstring>
#include <limits>
#include <unordered_set>
#include <utility>

#include "trading_common/events.h"

namespace matchcore {
namespace {

constexpr std::uint64_t kMaxSnapshotId = 999999999999ULL;
constexpr std::size_t kKvBatchSize = 512;
constexpr std::size_t kMetaValueSize = 45;
constexpr std::size_t kOrderValueSize = 45;
constexpr std::array<char, 4> kMetaMagic{'M', 'C', 'S', '1'};
constexpr std::array<char, 4> kOrderMagic{'M', 'C', 'O', '1'};

bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy || side == trading::Side::kSell;
}

bool FormatFixed(std::uint64_t value, std::size_t width,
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

std::string SymbolText(trading::SymbolId symbol_id) {
  return std::to_string(symbol_id);
}

std::string MetaKey(trading::SymbolId symbol_id) {
  return "mc/snap/" + SymbolText(symbol_id) + "/meta";
}

std::optional<std::string> OrderPrefix(trading::SymbolId symbol_id,
                                       std::uint64_t snap_id) {
  std::string snap_text;
  if (!FormatFixed(snap_id, 12, &snap_text)) {
    return std::nullopt;
  }
  return "mc/snap/" + SymbolText(symbol_id) + "/" + snap_text + "/ord/";
}

std::optional<std::string> OrderKey(trading::SymbolId symbol_id,
                                    std::uint64_t snap_id,
                                    trading::SeqNum seq_num) {
  std::optional<std::string> prefix = OrderPrefix(symbol_id, snap_id);
  std::string seq_text;
  if (!prefix.has_value() || !FormatFixed(seq_num, 20, &seq_text)) {
    return std::nullopt;
  }
  return *prefix + seq_text;
}

std::optional<std::string> JournalKey(trading::SymbolId symbol_id,
                                      trading::SeqNum seq_num) {
  std::string seq_text;
  if (!FormatFixed(seq_num, 20, &seq_text)) {
    return std::nullopt;
  }
  return "mc/wal/" + SymbolText(symbol_id) + "/" + seq_text;
}

std::string JournalPrefix(trading::SymbolId symbol_id) {
  return "mc/wal/" + SymbolText(symbol_id) + "/";
}

bool PrefixEnd(std::string_view prefix, std::string* end) {
  if (prefix.empty()) {
    return false;
  }
  std::string value(prefix);
  for (std::size_t index = value.size(); index > 0; --index) {
    const unsigned char byte =
        static_cast<unsigned char>(value[index - 1]);
    if (byte == 0xff) {
      continue;
    }
    value[index - 1] = static_cast<char>(byte + 1);
    value.resize(index);
    *end = std::move(value);
    return true;
  }
  return false;
}

void AppendU64(std::string* output, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    output->push_back(static_cast<char>((value >> shift) & 0xff));
  }
}

void AppendI64(std::string* output, std::int64_t value) {
  AppendU64(output, std::bit_cast<std::uint64_t>(value));
}

bool ReadU64(std::string_view input, std::size_t offset,
             std::uint64_t* value) {
  if (offset > input.size() || input.size() - offset < sizeof(uint64_t)) {
    return false;
  }
  std::uint64_t result = 0;
  for (std::size_t index = 0; index < sizeof(uint64_t); ++index) {
    result = (result << 8) |
             static_cast<unsigned char>(input[offset + index]);
  }
  *value = result;
  return true;
}

std::int64_t ReadI64(std::string_view input, std::size_t offset) {
  std::uint64_t value = 0;
  static_cast<void>(ReadU64(input, offset, &value));
  return std::bit_cast<std::int64_t>(value);
}

std::string EncodeMetadata(const SnapshotMetadata& metadata) {
  std::string output(kMetaMagic.begin(), kMetaMagic.end());
  AppendU64(&output, metadata.latest_snap_id);
  AppendU64(&output, metadata.last_seq_num);
  AppendU64(&output, metadata.last_feed_seq_num);

  std::uint8_t flags = 0;
  if (metadata.best_bid.has_value()) {
    flags |= 0x01;
  }
  if (metadata.best_ask.has_value()) {
    flags |= 0x02;
  }
  output.push_back(static_cast<char>(flags));
  AppendI64(&output, metadata.best_bid.value_or(0));
  AppendI64(&output, metadata.best_ask.value_or(0));
  return output;
}

bool DecodeMetadata(std::string_view input, SnapshotMetadata* metadata) {
  if (input.size() != kMetaValueSize ||
      !std::equal(kMetaMagic.begin(), kMetaMagic.end(), input.begin())) {
    return false;
  }

  SnapshotMetadata decoded;
  if (!ReadU64(input, 4, &decoded.latest_snap_id) ||
      !ReadU64(input, 12, &decoded.last_seq_num) ||
      !ReadU64(input, 20, &decoded.last_feed_seq_num)) {
    return false;
  }

  const std::uint8_t flags =
      static_cast<unsigned char>(input[28]);
  if ((flags & ~0x03U) != 0 ||
      decoded.latest_snap_id == 0 ||
      decoded.latest_snap_id > kMaxSnapshotId) {
    return false;
  }

  const std::int64_t best_bid = ReadI64(input, 29);
  const std::int64_t best_ask = ReadI64(input, 37);
  if ((flags & 0x01U) != 0) {
    if (best_bid <= 0) {
      return false;
    }
    decoded.best_bid = best_bid;
  } else if (best_bid != 0) {
    return false;
  }
  if ((flags & 0x02U) != 0) {
    if (best_ask <= 0) {
      return false;
    }
    decoded.best_ask = best_ask;
  } else if (best_ask != 0) {
    return false;
  }

  *metadata = decoded;
  return true;
}

std::string EncodeOrder(const OrderSnapshot& order) {
  std::string output(kOrderMagic.begin(), kOrderMagic.end());
  AppendU64(&output, order.seq_num);
  AppendU64(&output, order.order_id);
  AppendU64(&output, order.account_id);
  AppendI64(&output, order.price);
  AppendI64(&output, order.leaves_qty);
  output.push_back(static_cast<char>(order.side));
  return output;
}

bool DecodeOrder(std::string_view input, OrderSnapshot* order) {
  if (input.size() != kOrderValueSize ||
      !std::equal(kOrderMagic.begin(), kOrderMagic.end(), input.begin())) {
    return false;
  }

  OrderSnapshot decoded;
  if (!ReadU64(input, 4, &decoded.seq_num) ||
      !ReadU64(input, 12, &decoded.order_id) ||
      !ReadU64(input, 20, &decoded.account_id)) {
    return false;
  }
  decoded.price = ReadI64(input, 28);
  decoded.leaves_qty = ReadI64(input, 36);
  decoded.side =
      static_cast<trading::Side>(static_cast<unsigned char>(input[44]));

  if (decoded.seq_num == 0 || decoded.order_id == 0 ||
      decoded.price <= 0 || decoded.leaves_qty <= 0 ||
      !IsValidSide(decoded.side)) {
    return false;
  }
  *order = decoded;
  return true;
}

bool ParseDecimalKey(std::string_view key, std::string_view prefix,
                     std::size_t width, std::uint64_t* value) {
  if (!key.starts_with(prefix) ||
      key.size() != prefix.size() + width) {
    return false;
  }
  const std::string_view digits = key.substr(prefix.size());
  std::uint64_t parsed = 0;
  const auto [end, error] = std::from_chars(
      digits.data(), digits.data() + digits.size(), parsed);
  if (error != std::errc{} || end != digits.data() + digits.size()) {
    return false;
  }
  *value = parsed;
  return true;
}

bool LoadEntries(SnapshotKvClient& client, std::string_view prefix,
                 std::vector<SnapshotKvEntry>* entries) {
  std::string end;
  if (prefix.empty() || !PrefixEnd(prefix, &end)) {
    return false;
  }
  std::vector<SnapshotKvEntry> loaded;
  if (!client.Scan(prefix, end, &loaded)) {
    return false;
  }
  std::sort(loaded.begin(), loaded.end(),
            [](const SnapshotKvEntry& lhs, const SnapshotKvEntry& rhs) {
              return lhs.key < rhs.key;
            });
  *entries = std::move(loaded);
  return true;
}

bool ApplyMutations(
    SnapshotKvClient& client,
    const std::vector<SnapshotKvMutation>& mutations) {
  for (std::size_t offset = 0; offset < mutations.size();
       offset += kKvBatchSize) {
    const std::size_t count =
        std::min(kKvBatchSize, mutations.size() - offset);
    const std::span<const SnapshotKvMutation> batch(mutations.data() + offset,
                                                    count);
    if (!client.Apply(batch)) {
      return false;
    }
  }
  return true;
}

bool ClearPrefix(SnapshotKvClient& client, std::string_view prefix) {
  std::vector<SnapshotKvEntry> entries;
  if (!LoadEntries(client, prefix, &entries)) {
    return false;
  }

  std::vector<SnapshotKvMutation> deletes;
  deletes.reserve(entries.size());
  for (const SnapshotKvEntry& entry : entries) {
    deletes.push_back({SnapshotKvMutationType::kDelete, entry.key, {}});
  }
  return ApplyMutations(client, deletes);
}

bool IsValidOrders(std::span<const OrderSnapshot> orders,
                   trading::SeqNum last_seq_num) {
  std::unordered_set<trading::OrderId> order_ids;
  std::unordered_set<trading::SeqNum> seq_nums;
  for (const OrderSnapshot& order : orders) {
    if (order.seq_num == 0 || order.seq_num > last_seq_num ||
        order.order_id == 0 || order.price <= 0 ||
        order.leaves_qty <= 0 || !IsValidSide(order.side) ||
        !order_ids.insert(order.order_id).second ||
        !seq_nums.insert(order.seq_num).second) {
      return false;
    }
  }
  return true;
}

SnapshotMetadata BuildMetadata(std::uint64_t snap_id,
                               trading::SeqNum seq_num,
                               trading::SeqNum feed_seq_num,
                               std::span<const OrderSnapshot> orders) {
  SnapshotMetadata metadata{
      .latest_snap_id = snap_id,
      .last_seq_num = seq_num,
      .last_feed_seq_num = feed_seq_num,
      .best_bid = std::nullopt,
      .best_ask = std::nullopt,
  };
  for (const OrderSnapshot& order : orders) {
    if (order.side == trading::Side::kBuy) {
      metadata.best_bid =
          metadata.best_bid.has_value()
              ? std::max(*metadata.best_bid, order.price)
              : order.price;
    } else {
      metadata.best_ask =
          metadata.best_ask.has_value()
              ? std::min(*metadata.best_ask, order.price)
              : order.price;
    }
  }
  return metadata;
}

bool ReadCurrentMetadata(SnapshotKvClient& client,
                         trading::SymbolId symbol_id,
                         bool* found, SnapshotMetadata* metadata) {
  std::string value;
  const SnapshotKvGetStatus status = client.Get(MetaKey(symbol_id), &value);
  if (status == SnapshotKvGetStatus::kError) {
    return false;
  }
  if (status == SnapshotKvGetStatus::kNotFound) {
    *found = false;
    *metadata = {};
    return true;
  }
  if (!DecodeMetadata(value, metadata)) {
    return false;
  }
  *found = true;
  return true;
}

bool DecodeSnapshotOrders(trading::SymbolId symbol_id,
                          const SnapshotMetadata& metadata,
                          const std::vector<SnapshotKvEntry>& entries,
                          std::vector<OrderSnapshot>* orders) {
  const std::optional<std::string> prefix =
      OrderPrefix(symbol_id, metadata.latest_snap_id);
  if (!prefix.has_value()) {
    return false;
  }

  std::unordered_set<trading::OrderId> order_ids;
  std::unordered_set<trading::SeqNum> seq_nums;
  std::vector<OrderSnapshot> decoded;
  decoded.reserve(entries.size());
  for (const SnapshotKvEntry& entry : entries) {
    std::uint64_t key_seq = 0;
    OrderSnapshot order;
    if (!ParseDecimalKey(entry.key, *prefix, 20, &key_seq) ||
        !DecodeOrder(entry.value, &order) ||
        order.seq_num != key_seq ||
        order.seq_num > metadata.last_seq_num ||
        !order_ids.insert(order.order_id).second ||
        !seq_nums.insert(order.seq_num).second) {
      return false;
    }
    decoded.push_back(order);
  }

  const SnapshotMetadata actual =
      BuildMetadata(metadata.latest_snap_id, metadata.last_seq_num,
                    metadata.last_feed_seq_num, decoded);
  if (actual.best_bid != metadata.best_bid ||
      actual.best_ask != metadata.best_ask ||
      (actual.best_bid.has_value() && actual.best_ask.has_value() &&
       *actual.best_bid >= *actual.best_ask)) {
    return false;
  }
  *orders = std::move(decoded);
  return true;
}

bool DecodeJournal(trading::SymbolId symbol_id,
                   const SnapshotMetadata& metadata,
                   const std::vector<SnapshotKvEntry>& entries,
                   std::vector<JournalEntry>* journal) {
  const std::string prefix = JournalPrefix(symbol_id);
  std::vector<JournalEntry> decoded;
  decoded.reserve(entries.size());
  for (const SnapshotKvEntry& entry : entries) {
    std::uint64_t key_seq = 0;
    if (!ParseDecimalKey(entry.key, prefix, 20, &key_seq) ||
        key_seq <= metadata.last_seq_num ||
        entry.value.size() != sizeof(trading::OrderCommand)) {
      return false;
    }

    trading::OrderCommand command;
    std::memcpy(&command, entry.value.data(), sizeof(command));
    if (command.symbol_id != symbol_id) {
      return false;
    }

    JournalEntry journal_entry;
    journal_entry.seq_num = key_seq;
    journal_entry.command.resize(sizeof(command));
    std::memcpy(journal_entry.command.data(), &command, sizeof(command));
    decoded.push_back(std::move(journal_entry));
  }
  *journal = std::move(decoded);
  return true;
}

}  // namespace

bool KvSnapshotStore::SaveSnapshot(
    trading::SymbolId symbol_id, std::uint64_t snap_id,
    trading::SeqNum seq_num, trading::SeqNum feed_seq_num,
    std::span<const OrderSnapshot> orders) {
  if (snap_id == 0 || snap_id > kMaxSnapshotId ||
      !IsValidOrders(orders, seq_num)) {
    return false;
  }

  bool found = false;
  SnapshotMetadata current;
  if (!ReadCurrentMetadata(client_, symbol_id, &found, &current)) {
    return false;
  }
  if (found) {
    if (snap_id != current.latest_snap_id + 1 ||
        seq_num < current.last_seq_num ||
        feed_seq_num < current.last_feed_seq_num) {
      return false;
    }
  } else if (snap_id != 1) {
    return false;
  }

  const SnapshotMetadata metadata =
      BuildMetadata(snap_id, seq_num, feed_seq_num, orders);
  // 交叉盘口不是有效快照，写入前直接拒绝。
  if (metadata.best_bid.has_value() && metadata.best_ask.has_value() &&
      *metadata.best_bid >= *metadata.best_ask) {
    return false;
  }

  // 清除失败重试可能留在目标世代的订单。
  const std::optional<std::string> prefix =
      OrderPrefix(symbol_id, snap_id);
  if (!prefix.has_value() || !ClearPrefix(client_, *prefix)) {
    return false;
  }

  std::vector<SnapshotKvMutation> writes;
  writes.reserve(orders.size());
  for (const OrderSnapshot& order : orders) {
    const std::optional<std::string> key =
        OrderKey(symbol_id, snap_id, order.seq_num);
    if (!key.has_value()) {
      return false;
    }
    writes.push_back(
        {SnapshotKvMutationType::kPut, *key, EncodeOrder(order)});
  }
  if (!ApplyMutations(client_, writes)) {
    return false;
  }

  // 全部订单写完后最后切换 meta，使旧快照在失败时保持有效。
  const SnapshotKvMutation meta_write{
      SnapshotKvMutationType::kPut, MetaKey(symbol_id),
      EncodeMetadata(metadata)};
  const std::array<SnapshotKvMutation, 1> meta_batch{meta_write};
  return client_.Apply(meta_batch);
}

bool KvSnapshotStore::CleanupOldSnapshot(trading::SymbolId symbol_id,
                                         std::uint64_t old_snap_id) {
  if (old_snap_id == 0) {
    return true;
  }
  if (old_snap_id > kMaxSnapshotId) {
    return false;
  }

  bool found = false;
  SnapshotMetadata current;
  if (!ReadCurrentMetadata(client_, symbol_id, &found, &current)) {
    return false;
  }
  // 当前及未来世代禁止通过旧快照清理入口删除。
  if (found && old_snap_id >= current.latest_snap_id) {
    return false;
  }

  const std::optional<std::string> prefix =
      OrderPrefix(symbol_id, old_snap_id);
  return prefix.has_value() && ClearPrefix(client_, *prefix);
}

bool KvSnapshotStore::AppendJournal(
    trading::SymbolId symbol_id, trading::SeqNum seq_num,
    std::span<const std::byte> command_bytes) {
  if (seq_num == 0 ||
      command_bytes.size() != sizeof(trading::OrderCommand)) {
    return false;
  }

  trading::OrderCommand command;
  std::memcpy(&command, command_bytes.data(), sizeof(command));
  if (command.symbol_id != symbol_id) {
    return false;
  }

  const std::optional<std::string> key =
      JournalKey(symbol_id, seq_num);
  if (!key.has_value()) {
    return false;
  }
  const SnapshotKvMutation mutation{
      SnapshotKvMutationType::kPut, *key,
      std::string(reinterpret_cast<const char*>(command_bytes.data()),
                  command_bytes.size())};
  const std::array<SnapshotKvMutation, 1> batch{mutation};
  return client_.Apply(batch);
}

bool KvSnapshotStore::LoadLatest(
    trading::SymbolId symbol_id, SnapshotMetadata* metadata,
    std::vector<OrderSnapshot>* orders,
    std::vector<JournalEntry>* journal) {
  if (metadata == nullptr || orders == nullptr || journal == nullptr) {
    return false;
  }

  std::string meta_value;
  const SnapshotKvGetStatus meta_status =
      client_.Get(MetaKey(symbol_id), &meta_value);
  if (meta_status == SnapshotKvGetStatus::kError) {
    return false;
  }
  if (meta_status == SnapshotKvGetStatus::kNotFound) {
    *metadata = {};
    orders->clear();
    journal->clear();
    return true;
  }

  SnapshotMetadata loaded_metadata;
  if (!DecodeMetadata(meta_value, &loaded_metadata)) {
    return false;
  }

  const std::optional<std::string> order_prefix =
      OrderPrefix(symbol_id, loaded_metadata.latest_snap_id);
  if (!order_prefix.has_value()) {
    return false;
  }
  std::vector<SnapshotKvEntry> order_entries;
  if (!LoadEntries(client_, *order_prefix, &order_entries)) {
    return false;
  }

  std::vector<OrderSnapshot> loaded_orders;
  if (!DecodeSnapshotOrders(symbol_id, loaded_metadata, order_entries,
                            &loaded_orders)) {
    return false;
  }

  std::vector<JournalEntry> loaded_journal;
  if (loaded_metadata.last_seq_num !=
      std::numeric_limits<trading::SeqNum>::max()) {
    std::optional<std::string> journal_start = JournalKey(
        symbol_id, loaded_metadata.last_seq_num + 1);
    std::string journal_end;
    const std::string journal_prefix = JournalPrefix(symbol_id);
    if (!journal_start.has_value() ||
        !PrefixEnd(journal_prefix, &journal_end)) {
      return false;
    }
    std::vector<SnapshotKvEntry> journal_entries;
    if (!client_.Scan(*journal_start, journal_end, &journal_entries)) {
      return false;
    }
    std::sort(
        journal_entries.begin(), journal_entries.end(),
        [](const SnapshotKvEntry& lhs, const SnapshotKvEntry& rhs) {
          return lhs.key < rhs.key;
        });
    if (!DecodeJournal(symbol_id, loaded_metadata, journal_entries,
                       &loaded_journal)) {
      return false;
    }
  }

  // 所有校验通过后再提交输出，保证失败时调用方状态不变。
  *metadata = loaded_metadata;
  *orders = std::move(loaded_orders);
  *journal = std::move(loaded_journal);
  return true;
}

}  // namespace matchcore
