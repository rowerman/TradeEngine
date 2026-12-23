#include "feedhub/storage/kv_market_store.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <limits>
#include <optional>
#include <unordered_set>
#include <utility>

namespace feedhub {

namespace {

constexpr std::uint64_t kNanosecondsPerMillisecond = 1'000'000ULL;
constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000ULL;
constexpr std::size_t kL2TimestampWidth = 13;
constexpr std::size_t kBarTimestampWidth = 12;
constexpr std::size_t kTickTimestampWidth = 19;
constexpr std::size_t kSequenceWidth = 20;
constexpr std::size_t kL2ValueSize = 426;
constexpr std::size_t kBarValueSize = 74;
constexpr std::size_t kTickValueSize = 41;
constexpr std::size_t kCheckpointValueSize = 20;
constexpr std::array<char, 4> kL2Magic{'F', 'H', 'L', '2'};
constexpr std::array<char, 4> kBarMagic{'F', 'H', 'B', 'R'};
constexpr std::array<char, 4> kTickMagic{'F', 'H', 'T', 'K'};
constexpr std::array<char, 4> kCheckpointMagic{'F', 'H', 'C', 'P'};

[[nodiscard]] bool FormatFixed(
    std::uint64_t value,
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

[[nodiscard]] bool ParseFixed(
    std::string_view input,
    std::size_t width,
    std::uint64_t* value) {
  if (input.size() != width) {
    return false;
  }
  std::uint64_t parsed = 0;
  const auto [end, error] = std::from_chars(
      input.data(), input.data() + input.size(), parsed);
  if (error != std::errc{} || end != input.data() + input.size()) {
    return false;
  }
  *value = parsed;
  return true;
}

[[nodiscard]] std::uint64_t CeilDiv(
    std::uint64_t value,
    std::uint64_t divisor) noexcept {
  return value / divisor + (value % divisor != 0 ? 1 : 0);
}

void AppendU8(std::string* output, std::uint8_t value) {
  output->push_back(static_cast<char>(value));
}

void AppendU32(std::string* output, std::uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    output->push_back(static_cast<char>((value >> shift) & 0xffU));
  }
}

void AppendU64(std::string* output, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    output->push_back(static_cast<char>((value >> shift) & 0xffU));
  }
}

void AppendI64(std::string* output, std::int64_t value) {
  AppendU64(output, std::bit_cast<std::uint64_t>(value));
}

[[nodiscard]] bool ReadU8(
    std::string_view input,
    std::size_t offset,
    std::uint8_t* value) {
  if (offset >= input.size()) {
    return false;
  }
  *value = static_cast<std::uint8_t>(
      static_cast<unsigned char>(input[offset]));
  return true;
}

[[nodiscard]] bool ReadU32(
    std::string_view input,
    std::size_t offset,
    std::uint32_t* value) {
  if (offset > input.size() || input.size() - offset < sizeof(std::uint32_t)) {
    return false;
  }
  std::uint32_t result = 0;
  for (std::size_t index = 0; index < sizeof(std::uint32_t); ++index) {
    result = (result << 8) |
             static_cast<unsigned char>(input[offset + index]);
  }
  *value = result;
  return true;
}

[[nodiscard]] bool ReadU64(
    std::string_view input,
    std::size_t offset,
    std::uint64_t* value) {
  if (offset > input.size() || input.size() - offset < sizeof(std::uint64_t)) {
    return false;
  }
  std::uint64_t result = 0;
  for (std::size_t index = 0; index < sizeof(std::uint64_t); ++index) {
    result = (result << 8) |
             static_cast<unsigned char>(input[offset + index]);
  }
  *value = result;
  return true;
}

[[nodiscard]] bool ReadI64(
    std::string_view input,
    std::size_t offset,
    std::int64_t* value) {
  std::uint64_t raw = 0;
  if (!ReadU64(input, offset, &raw)) {
    return false;
  }
  *value = std::bit_cast<std::int64_t>(raw);
  return true;
}

[[nodiscard]] bool HasMagic(
    std::string_view input,
    const std::array<char, 4>& magic) {
  return input.size() >= magic.size() &&
         std::equal(magic.begin(), magic.end(), input.begin());
}

[[nodiscard]] bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy ||
         side == trading::Side::kSell;
}

[[nodiscard]] const char* PeriodText(BarPeriod period) noexcept {
  switch (period) {
    case BarPeriod::k1s:
      return "1s";
    case BarPeriod::k1m:
      return "1m";
    case BarPeriod::k5m:
      return "5m";
    case BarPeriod::k1d:
      return "1d";
  }
  return nullptr;
}

[[nodiscard]] std::string SymbolText(
    trading::SymbolId symbol_id) {
  return std::to_string(symbol_id);
}

[[nodiscard]] std::string L2Prefix(
    trading::SymbolId symbol_id) {
  return "md/l2/" + SymbolText(symbol_id) + "/";
}

[[nodiscard]] std::optional<std::string> L2Key(
    trading::SymbolId symbol_id,
    std::uint64_t timestamp_ms) {
  std::string timestamp;
  if (!FormatFixed(timestamp_ms, kL2TimestampWidth, &timestamp)) {
    return std::nullopt;
  }
  return L2Prefix(symbol_id) + timestamp;
}

[[nodiscard]] std::string BarPrefix(
    trading::SymbolId symbol_id,
    BarPeriod period) {
  return "md/bar/" + SymbolText(symbol_id) + "/" +
         PeriodText(period) + "/";
}

[[nodiscard]] std::optional<std::string> BarKey(
    trading::SymbolId symbol_id,
    BarPeriod period,
    std::uint64_t timestamp_sec) {
  std::string timestamp;
  if (!FormatFixed(timestamp_sec, kBarTimestampWidth, &timestamp)) {
    return std::nullopt;
  }
  return BarPrefix(symbol_id, period) + timestamp;
}

[[nodiscard]] std::string TickPrefix(
    trading::SymbolId symbol_id) {
  return "md/tick/" + SymbolText(symbol_id) + "/";
}

[[nodiscard]] std::optional<std::string> TickKey(
    const MarketTickRecord& tick) {
  std::string timestamp;
  std::string sequence;
  if (!FormatFixed(tick.timestamp_ns, kTickTimestampWidth, &timestamp) ||
      !FormatFixed(tick.feed_seq_num, kSequenceWidth, &sequence)) {
    return std::nullopt;
  }
  return TickPrefix(tick.symbol_id) + timestamp + "_" + sequence;
}

[[nodiscard]] bool ValidateRange(
    std::uint64_t start_ts_ns,
    std::uint64_t end_ts_ns,
    std::size_t limit,
    const void* output) noexcept {
  return output != nullptr && start_ts_ns < end_ts_ns && limit > 0;
}

[[nodiscard]] bool BuildTimeRange(
    std::string_view prefix,
    std::uint64_t start_units,
    std::uint64_t end_units,
    std::size_t width,
    std::string* start_key,
    std::string* end_key) {
  // 固定宽度时间字段保证同一前缀下按字典序排列。
  std::string start_timestamp;
  std::string end_timestamp;
  if (!FormatFixed(start_units, width, &start_timestamp) ||
      !FormatFixed(end_units, width, &end_timestamp)) {
    return false;
  }
  *start_key = std::string(prefix) + start_timestamp;
  *end_key = std::string(prefix) + end_timestamp;
  return true;
}

[[nodiscard]] bool LoadEntries(
    MarketKvClient& client,
    std::string_view start_key,
    std::string_view end_key,
    std::vector<MarketKvEntry>* entries) {
  std::vector<MarketKvEntry> loaded;
  if (!client.Scan(start_key, end_key, &loaded)) {
    return false;
  }
  std::sort(
      loaded.begin(), loaded.end(),
      [](const MarketKvEntry& lhs, const MarketKvEntry& rhs) {
        return lhs.key < rhs.key;
      });
  *entries = std::move(loaded);
  return true;
}

[[nodiscard]] bool IsValidL2Snapshot(
    const L2Snapshot& snapshot) {
  if (snapshot.bid_count > kMaxL2Depth ||
      snapshot.ask_count > kMaxL2Depth) {
    return false;
  }
  for (std::size_t index = 0; index < snapshot.bid_count; ++index) {
    const L2Level& level = snapshot.bids[index];
    if (level.price <= 0 || level.total_qty <= 0 ||
        level.order_count == 0 ||
        (index > 0 &&
         snapshot.bids[index - 1].price <= level.price)) {
      return false;
    }
  }
  for (std::size_t index = 0; index < snapshot.ask_count; ++index) {
    const L2Level& level = snapshot.asks[index];
    if (level.price <= 0 || level.total_qty <= 0 ||
        level.order_count == 0 ||
        (index > 0 &&
         snapshot.asks[index - 1].price >= level.price)) {
      return false;
    }
  }
  return snapshot.bid_count == 0 || snapshot.ask_count == 0 ||
         snapshot.bids[0].price < snapshot.asks[0].price;
}

[[nodiscard]] std::string EncodeL2Snapshot(
    const L2Snapshot& snapshot) {
  std::string output(kL2Magic.begin(), kL2Magic.end());
  AppendU32(&output, snapshot.symbol_id);
  AppendU64(&output, snapshot.last_feed_seq_num);
  AppendU64(&output, snapshot.timestamp_ns);
  AppendU8(&output, static_cast<std::uint8_t>(snapshot.bid_count));
  AppendU8(&output, static_cast<std::uint8_t>(snapshot.ask_count));
  for (std::size_t index = 0; index < kMaxL2Depth; ++index) {
    const L2Level level =
        index < snapshot.bid_count ? snapshot.bids[index] : L2Level{};
    AppendI64(&output, level.price);
    AppendI64(&output, level.total_qty);
    AppendU32(&output, level.order_count);
  }
  for (std::size_t index = 0; index < kMaxL2Depth; ++index) {
    const L2Level level =
        index < snapshot.ask_count ? snapshot.asks[index] : L2Level{};
    AppendI64(&output, level.price);
    AppendI64(&output, level.total_qty);
    AppendU32(&output, level.order_count);
  }
  return output;
}

[[nodiscard]] bool DecodeL2Snapshot(
    std::string_view value,
    trading::SymbolId symbol_id,
    std::uint64_t key_timestamp_ms,
    L2Snapshot* snapshot) {
  if (value.size() != kL2ValueSize || !HasMagic(value, kL2Magic)) {
    return false;
  }

  L2Snapshot decoded;
  std::uint8_t bid_count = 0;
  std::uint8_t ask_count = 0;
  if (!ReadU32(value, 4, &decoded.symbol_id) ||
      !ReadU64(value, 8, &decoded.last_feed_seq_num) ||
      !ReadU64(value, 16, &decoded.timestamp_ns) ||
      !ReadU8(value, 24, &bid_count) ||
      !ReadU8(value, 25, &ask_count)) {
    return false;
  }
  decoded.bid_count = bid_count;
  decoded.ask_count = ask_count;

  std::size_t offset = 26;
  for (std::size_t index = 0; index < kMaxL2Depth; ++index) {
    L2Level& level = decoded.bids[index];
    if (!ReadI64(value, offset, &level.price) ||
        !ReadI64(value, offset + 8, &level.total_qty) ||
        !ReadU32(value, offset + 16, &level.order_count)) {
      return false;
    }
    offset += 20;
  }
  for (std::size_t index = 0; index < kMaxL2Depth; ++index) {
    L2Level& level = decoded.asks[index];
    if (!ReadI64(value, offset, &level.price) ||
        !ReadI64(value, offset + 8, &level.total_qty) ||
        !ReadU32(value, offset + 16, &level.order_count)) {
      return false;
    }
    offset += 20;
  }

  if (decoded.symbol_id != symbol_id ||
      decoded.timestamp_ns / kNanosecondsPerMillisecond !=
          key_timestamp_ms ||
      !IsValidL2Snapshot(decoded)) {
    return false;
  }
  *snapshot = decoded;
  return true;
}

[[nodiscard]] bool IsValidBar(const OhlcvBar& bar) {
  return PeriodText(bar.period) != nullptr &&
         bar.start_time_ns % kNanosecondsPerSecond == 0 &&
         bar.end_time_ns > bar.start_time_ns &&
         bar.open > 0 && bar.high > 0 && bar.low > 0 &&
         bar.close > 0 && bar.high >= std::max(bar.open, bar.close) &&
         bar.low <= std::min(bar.open, bar.close) &&
         bar.volume > 0 && bar.turnover > 0;
}

[[nodiscard]] std::string EncodeBar(const OhlcvBar& bar) {
  std::string output(kBarMagic.begin(), kBarMagic.end());
  AppendU32(&output, bar.symbol_id);
  AppendU8(&output, static_cast<std::uint8_t>(bar.period));
  AppendU8(&output, bar.is_incomplete ? 1 : 0);
  AppendU64(&output, bar.start_time_ns);
  AppendU64(&output, bar.end_time_ns);
  AppendI64(&output, bar.open);
  AppendI64(&output, bar.high);
  AppendI64(&output, bar.low);
  AppendI64(&output, bar.close);
  AppendI64(&output, bar.volume);
  AppendI64(&output, bar.turnover);
  return output;
}

[[nodiscard]] bool DecodeBar(
    std::string_view value,
    trading::SymbolId symbol_id,
    BarPeriod period,
    std::uint64_t key_timestamp_sec,
    OhlcvBar* bar) {
  if (value.size() != kBarValueSize || !HasMagic(value, kBarMagic)) {
    return false;
  }

  OhlcvBar decoded;
  std::uint8_t period_value = 0;
  std::uint8_t incomplete = 0;
  if (!ReadU32(value, 4, &decoded.symbol_id) ||
      !ReadU8(value, 8, &period_value) ||
      !ReadU8(value, 9, &incomplete) ||
      !ReadU64(value, 10, &decoded.start_time_ns) ||
      !ReadU64(value, 18, &decoded.end_time_ns) ||
      !ReadI64(value, 26, &decoded.open) ||
      !ReadI64(value, 34, &decoded.high) ||
      !ReadI64(value, 42, &decoded.low) ||
      !ReadI64(value, 50, &decoded.close) ||
      !ReadI64(value, 58, &decoded.volume) ||
      !ReadI64(value, 66, &decoded.turnover)) {
    return false;
  }
  decoded.period = static_cast<BarPeriod>(period_value);
  decoded.is_incomplete = incomplete != 0;

  if (incomplete > 1 || decoded.symbol_id != symbol_id ||
      decoded.period != period ||
      decoded.start_time_ns / kNanosecondsPerSecond !=
          key_timestamp_sec ||
      !IsValidBar(decoded)) {
    return false;
  }
  *bar = decoded;
  return true;
}

[[nodiscard]] bool IsValidTick(
    const MarketTickRecord& tick) noexcept {
  return tick.feed_seq_num > 0 && tick.price > 0 && tick.qty > 0 &&
         IsValidSide(tick.aggressor_side);
}

[[nodiscard]] std::string EncodeTick(
    const MarketTickRecord& tick) {
  std::string output(kTickMagic.begin(), kTickMagic.end());
  AppendU32(&output, tick.symbol_id);
  AppendU8(&output, static_cast<std::uint8_t>(tick.aggressor_side));
  AppendU64(&output, tick.timestamp_ns);
  AppendU64(&output, tick.feed_seq_num);
  AppendI64(&output, tick.price);
  AppendI64(&output, tick.qty);
  return output;
}

[[nodiscard]] bool ParseTickKey(
    std::string_view key,
    trading::SymbolId symbol_id,
    std::uint64_t* timestamp_ns,
    trading::SeqNum* feed_seq_num) {
  const std::string prefix = TickPrefix(symbol_id);
  constexpr std::size_t kTimestampOffset = 0;
  if (!key.starts_with(prefix) ||
      key.size() != prefix.size() + kTickTimestampWidth + 1 +
                        kSequenceWidth) {
    return false;
  }
  const std::string_view suffix = key.substr(prefix.size());
  return suffix[kTickTimestampWidth] == '_' &&
         ParseFixed(
             suffix.substr(kTimestampOffset, kTickTimestampWidth),
             kTickTimestampWidth, timestamp_ns) &&
         ParseFixed(
             suffix.substr(kTickTimestampWidth + 1),
             kSequenceWidth, feed_seq_num);
}

[[nodiscard]] bool DecodeTick(
    const MarketKvEntry& entry,
    trading::SymbolId symbol_id,
    MarketTickRecord* tick) {
  if (entry.value.size() != kTickValueSize ||
      !HasMagic(entry.value, kTickMagic)) {
    return false;
  }

  MarketTickRecord decoded;
  std::uint8_t side = 0;
  if (!ReadU32(entry.value, 4, &decoded.symbol_id) ||
      !ReadU8(entry.value, 8, &side) ||
      !ReadU64(entry.value, 9, &decoded.timestamp_ns) ||
      !ReadU64(entry.value, 17, &decoded.feed_seq_num) ||
      !ReadI64(entry.value, 25, &decoded.price) ||
      !ReadI64(entry.value, 33, &decoded.qty)) {
    return false;
  }
  decoded.aggressor_side =
      static_cast<trading::Side>(side);

  std::uint64_t key_timestamp = 0;
  trading::SeqNum key_sequence = 0;
  if (!ParseTickKey(
          entry.key, symbol_id, &key_timestamp, &key_sequence) ||
      decoded.symbol_id != symbol_id ||
      decoded.timestamp_ns != key_timestamp ||
      decoded.feed_seq_num != key_sequence ||
      !IsValidTick(decoded)) {
    return false;
  }
  *tick = decoded;
  return true;
}

[[nodiscard]] std::optional<std::string> CheckpointKey(
    std::string_view feed_id) {
  if (feed_id.empty() || feed_id.find('/') != std::string_view::npos ||
      feed_id.find('\0') != std::string_view::npos) {
    return std::nullopt;
  }
  return "md/ckpt/" + std::string(feed_id);
}

[[nodiscard]] std::string EncodeCheckpoint(
    const FeedCheckpoint& checkpoint) {
  std::string output(kCheckpointMagic.begin(), kCheckpointMagic.end());
  AppendU64(&output, checkpoint.last_feed_seq_num);
  AppendU64(&output, checkpoint.timestamp_ns);
  return output;
}

[[nodiscard]] bool DecodeCheckpoint(
    std::string_view value,
    FeedCheckpoint* checkpoint) {
  if (value.size() != kCheckpointValueSize ||
      !HasMagic(value, kCheckpointMagic)) {
    return false;
  }
  FeedCheckpoint decoded;
  if (!ReadU64(value, 4, &decoded.last_feed_seq_num) ||
      !ReadU64(value, 12, &decoded.timestamp_ns) ||
      decoded.last_feed_seq_num == 0) {
    return false;
  }
  *checkpoint = decoded;
  return true;
}

[[nodiscard]] bool ParseL2KeyTimestamp(
    std::string_view key,
    trading::SymbolId symbol_id,
    std::uint64_t* timestamp_ms) {
  const std::string prefix = L2Prefix(symbol_id);
  return key.starts_with(prefix) &&
         ParseFixed(
             key.substr(prefix.size()), kL2TimestampWidth, timestamp_ms);
}

[[nodiscard]] bool ParseBarKeyTimestamp(
    std::string_view key,
    trading::SymbolId symbol_id,
    BarPeriod period,
    std::uint64_t* timestamp_sec) {
  const std::string prefix = BarPrefix(symbol_id, period);
  return key.starts_with(prefix) &&
         ParseFixed(
             key.substr(prefix.size()), kBarTimestampWidth,
             timestamp_sec);
}

}  // namespace

KvMarketStore::KvMarketStore(MarketKvClient& client) noexcept
    : client_(client) {}

bool KvMarketStore::WriteL2SnapshotsBatch(
    std::span<const L2Snapshot> snapshots) {
  if (snapshots.empty()) {
    return true;
  }

  std::vector<MarketKvMutation> mutations;
  mutations.reserve(snapshots.size());
  std::unordered_set<std::string> keys;
  for (const L2Snapshot& snapshot : snapshots) {
    const std::uint64_t timestamp_ms =
        snapshot.timestamp_ns / kNanosecondsPerMillisecond;
    const std::optional<std::string> key =
        L2Key(snapshot.symbol_id, timestamp_ms);
    // 整个批次校验通过后再调用 KV，避免提交部分无效数据。
    if (!IsValidL2Snapshot(snapshot) || !key.has_value() ||
        !keys.insert(*key).second) {
      return false;
    }
    mutations.push_back({
        .type = MarketKvMutationType::kPut,
        .key = *key,
        .value = EncodeL2Snapshot(snapshot),
    });
  }
  return client_.Apply(mutations);
}

bool KvMarketStore::QueryL2Snapshots(
    trading::SymbolId symbol_id,
    std::uint64_t start_ts_ns,
    std::uint64_t end_ts_ns,
    std::size_t limit,
    std::vector<L2Snapshot>* snapshots) const {
  if (!ValidateRange(start_ts_ns, end_ts_ns, limit, snapshots)) {
    return false;
  }

  std::string start_key;
  std::string end_key;
  const std::string prefix = L2Prefix(symbol_id);
  if (!BuildTimeRange(
          prefix,
          start_ts_ns / kNanosecondsPerMillisecond,
          CeilDiv(end_ts_ns, kNanosecondsPerMillisecond),
          kL2TimestampWidth, &start_key, &end_key)) {
    return false;
  }

  std::vector<MarketKvEntry> entries;
  if (!LoadEntries(client_, start_key, end_key, &entries)) {
    return false;
  }

  std::vector<L2Snapshot> loaded;
  for (const MarketKvEntry& entry : entries) {
    std::uint64_t key_timestamp_ms = 0;
    L2Snapshot snapshot;
    if (!ParseL2KeyTimestamp(
            entry.key, symbol_id, &key_timestamp_ms) ||
        !DecodeL2Snapshot(
            entry.value, symbol_id, key_timestamp_ms, &snapshot)) {
      return false;
    }
    // Key 只保留毫秒，按载荷中的纳秒时间复核半开查询边界。
    if (snapshot.timestamp_ns >= start_ts_ns &&
        snapshot.timestamp_ns < end_ts_ns) {
      loaded.push_back(snapshot);
    }
  }
  if (loaded.size() > limit) {
    loaded.resize(limit);
  }
  *snapshots = std::move(loaded);
  return true;
}

bool KvMarketStore::WriteBarsBatch(
    std::span<const OhlcvBar> bars) {
  if (bars.empty()) {
    return true;
  }

  std::vector<MarketKvMutation> mutations;
  mutations.reserve(bars.size());
  std::unordered_set<std::string> keys;
  for (const OhlcvBar& bar : bars) {
    if (!IsValidBar(bar)) {
      return false;
    }
    const std::uint64_t timestamp_sec =
        bar.start_time_ns / kNanosecondsPerSecond;
    const std::optional<std::string> key =
        BarKey(bar.symbol_id, bar.period, timestamp_sec);
    if (!key.has_value() || !keys.insert(*key).second) {
      return false;
    }
    mutations.push_back({
        .type = MarketKvMutationType::kPut,
        .key = *key,
        .value = EncodeBar(bar),
    });
  }
  return client_.Apply(mutations);
}

bool KvMarketStore::QueryBars(
    trading::SymbolId symbol_id,
    BarPeriod period,
    std::uint64_t start_ts_ns,
    std::uint64_t end_ts_ns,
    std::size_t limit,
    std::vector<OhlcvBar>* bars) const {
  if (!ValidateRange(start_ts_ns, end_ts_ns, limit, bars) ||
      PeriodText(period) == nullptr) {
    return false;
  }

  std::string start_key;
  std::string end_key;
  const std::string prefix = BarPrefix(symbol_id, period);
  if (!BuildTimeRange(
          prefix,
          start_ts_ns / kNanosecondsPerSecond,
          CeilDiv(end_ts_ns, kNanosecondsPerSecond),
          kBarTimestampWidth, &start_key, &end_key)) {
    return false;
  }

  std::vector<MarketKvEntry> entries;
  if (!LoadEntries(client_, start_key, end_key, &entries)) {
    return false;
  }

  std::vector<OhlcvBar> loaded;
  for (const MarketKvEntry& entry : entries) {
    std::uint64_t key_timestamp_sec = 0;
    OhlcvBar bar;
    if (!ParseBarKeyTimestamp(
            entry.key, symbol_id, period, &key_timestamp_sec) ||
        !DecodeBar(
            entry.value, symbol_id, period, key_timestamp_sec, &bar)) {
      return false;
    }
    // 秒级 Key 可能包含在纳秒边界内，按完整载荷复核范围。
    if (bar.start_time_ns >= start_ts_ns &&
        bar.start_time_ns < end_ts_ns) {
      loaded.push_back(bar);
    }
  }
  if (loaded.size() > limit) {
    loaded.resize(limit);
  }
  *bars = std::move(loaded);
  return true;
}

bool KvMarketStore::WriteTicksBatch(
    std::span<const MarketTickRecord> ticks) {
  if (ticks.empty()) {
    return true;
  }

  std::vector<MarketKvMutation> mutations;
  mutations.reserve(ticks.size());
  std::unordered_set<std::string> keys;
  for (const MarketTickRecord& tick : ticks) {
    const std::optional<std::string> key = TickKey(tick);
    if (!IsValidTick(tick) || !key.has_value() ||
        !keys.insert(*key).second) {
      return false;
    }
    mutations.push_back({
        .type = MarketKvMutationType::kPut,
        .key = *key,
        .value = EncodeTick(tick),
    });
  }
  return client_.Apply(mutations);
}

bool KvMarketStore::QueryTicks(
    trading::SymbolId symbol_id,
    std::uint64_t start_ts_ns,
    std::uint64_t end_ts_ns,
    std::size_t limit,
    std::vector<MarketTickRecord>* ticks) const {
  if (!ValidateRange(start_ts_ns, end_ts_ns, limit, ticks)) {
    return false;
  }

  std::string start_timestamp;
  std::string end_timestamp;
  if (!FormatFixed(
          start_ts_ns, kTickTimestampWidth, &start_timestamp) ||
      !FormatFixed(end_ts_ns, kTickTimestampWidth, &end_timestamp)) {
    return false;
  }
  const std::string prefix = TickPrefix(symbol_id);
  const std::string start_key = prefix + start_timestamp;
  const std::string end_key = prefix + end_timestamp;

  std::vector<MarketKvEntry> entries;
  if (!LoadEntries(client_, start_key, end_key, &entries)) {
    return false;
  }

  std::vector<MarketTickRecord> loaded;
  for (const MarketKvEntry& entry : entries) {
    MarketTickRecord tick;
    if (!DecodeTick(entry, symbol_id, &tick)) {
      return false;
    }
    // Tick 使用原始纳秒时间过滤，避免边界外的同秒数据混入。
    if (tick.timestamp_ns >= start_ts_ns &&
        tick.timestamp_ns < end_ts_ns) {
      loaded.push_back(tick);
    }
  }
  if (loaded.size() > limit) {
    loaded.resize(limit);
  }
  *ticks = std::move(loaded);
  return true;
}

bool KvMarketStore::UpdateCheckpoint(
    std::string_view feed_id,
    const FeedCheckpoint& checkpoint) {
  if (checkpoint.last_feed_seq_num == 0) {
    return false;
  }
  const std::optional<std::string> key =
      CheckpointKey(feed_id);
  if (!key.has_value()) {
    return false;
  }

  FeedCheckpoint current;
  bool found = false;
  if (!ReadCheckpoint(feed_id, &current, &found)) {
    return false;
  }
  // 断点只允许前进，防止恢复或重试把已处理位点写回旧值。
  if (found &&
      (checkpoint.last_feed_seq_num < current.last_feed_seq_num ||
       checkpoint.timestamp_ns < current.timestamp_ns)) {
    return false;
  }

  const MarketKvMutation mutation{
      .type = MarketKvMutationType::kPut,
      .key = *key,
      .value = EncodeCheckpoint(checkpoint),
  };
  const std::array<MarketKvMutation, 1> batch{mutation};
  return client_.Apply(batch);
}

bool KvMarketStore::ReadCheckpoint(
    std::string_view feed_id,
    FeedCheckpoint* checkpoint,
    bool* found) const {
  if (checkpoint == nullptr || found == nullptr) {
    return false;
  }
  const std::optional<std::string> key =
      CheckpointKey(feed_id);
  if (!key.has_value()) {
    return false;
  }

  std::string value;
  const MarketKvGetStatus status = client_.Get(*key, &value);
  if (status == MarketKvGetStatus::kError) {
    return false;
  }
  if (status == MarketKvGetStatus::kNotFound) {
    *checkpoint = {};
    *found = false;
    return true;
  }

  FeedCheckpoint decoded;
  if (!DecodeCheckpoint(value, &decoded)) {
    return false;
  }
  *checkpoint = decoded;
  *found = true;
  return true;
}

bool KvMarketStore::RegisterGap(
    std::string_view feed_id,
    trading::SeqNum start_seq,
    trading::SeqNum end_seq) {
  if (!CheckpointKey(feed_id).has_value() || start_seq == 0 ||
      end_seq < start_seq) {
    return false;
  }

  std::lock_guard lock{gaps_mutex_};
  std::vector<MarketGapRange>& gaps =
      pending_gaps_[std::string(feed_id)];
  gaps.push_back({
      .start_seq = start_seq,
      .end_seq = end_seq,
  });
  std::sort(
      gaps.begin(), gaps.end(),
      [](const MarketGapRange& lhs, const MarketGapRange& rhs) {
        return lhs.start_seq < rhs.start_seq;
      });

  std::vector<MarketGapRange> merged;
  merged.reserve(gaps.size());
  for (const MarketGapRange& gap : gaps) {
    const bool adjacent =
        !merged.empty() &&
        merged.back().end_seq !=
            std::numeric_limits<trading::SeqNum>::max() &&
        gap.start_seq == merged.back().end_seq + 1;
    if (merged.empty() ||
        (gap.start_seq > merged.back().end_seq && !adjacent)) {
      merged.push_back(gap);
    } else {
      merged.back().end_seq =
          std::max(merged.back().end_seq, gap.end_seq);
    }
  }
  gaps = std::move(merged);
  return true;
}

bool KvMarketStore::PendingGaps(
    std::string_view feed_id,
    std::vector<MarketGapRange>* gaps) const {
  if (!CheckpointKey(feed_id).has_value() || gaps == nullptr) {
    return false;
  }
  std::lock_guard lock{gaps_mutex_};
  const auto iterator = pending_gaps_.find(std::string(feed_id));
  if (iterator == pending_gaps_.end()) {
    gaps->clear();
  } else {
    *gaps = iterator->second;
  }
  return true;
}

bool KvMarketStore::ResolveGap(
    std::string_view feed_id,
    trading::SeqNum start_seq,
    trading::SeqNum end_seq) {
  if (!CheckpointKey(feed_id).has_value() || start_seq == 0 ||
      end_seq < start_seq) {
    return false;
  }

  std::lock_guard lock{gaps_mutex_};
  const auto iterator = pending_gaps_.find(std::string(feed_id));
  if (iterator == pending_gaps_.end()) {
    return true;
  }

  std::vector<MarketGapRange> remaining;
  remaining.reserve(iterator->second.size() + 1);
  for (const MarketGapRange& gap : iterator->second) {
    if (gap.end_seq < start_seq || gap.start_seq > end_seq) {
      remaining.push_back(gap);
      continue;
    }
    if (gap.start_seq < start_seq) {
      remaining.push_back({
          .start_seq = gap.start_seq,
          .end_seq = start_seq - 1,
      });
    }
    if (gap.end_seq > end_seq) {
      remaining.push_back({
          .start_seq = end_seq + 1,
          .end_seq = gap.end_seq,
      });
    }
  }

  if (remaining.empty()) {
    pending_gaps_.erase(iterator);
  } else {
    iterator->second = std::move(remaining);
  }
  return true;
}

}  // namespace feedhub
