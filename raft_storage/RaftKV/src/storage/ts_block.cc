#include "raftkv/storage/ts_block.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include "raftkv/common/coding.h"
#include "raftkv/storage/ts_codecs.h"

namespace raftkv {
namespace {

static_assert(sizeof(double) == sizeof(uint64_t),
              "TickValue requires 64-bit double");
static_assert(sizeof(int64_t) == sizeof(uint64_t),
              "TickValue requires 64-bit int64_t");

// 通过位拷贝将 double 转为 uint64_t，保留 -0.0 与 NaN payload。
uint64_t DoubleToBits(double value) {
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

// 追加 4 字节小端整数到字符串。
void AppendFixed32(std::string* dst, uint32_t value) {
  char buf[4];
  EncodeFixed32(buf, value);
  dst->append(buf, sizeof(buf));
}

// 追加一列：uint32_t 小端长度 + 列字节；长度超限时返回 false。
bool AppendColumn(const std::string& column, std::string* dst) {
  if (column.size() > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  AppendFixed32(dst, static_cast<uint32_t>(column.size()));
  dst->append(column);
  return true;
}

// 从 payload 的 offset 处读取一列，校验边界并推进 offset。
bool ReadColumn(Slice payload, size_t* offset, Slice* column) {
  if (*offset > payload.size() || payload.size() - *offset < 4) {
    return false;
  }
  const uint32_t column_len = DecodeFixed32(payload.data() + *offset);
  *offset += 4;
  if (column_len > payload.size() - *offset) {
    return false;
  }
  *column = Slice(payload.data() + *offset, column_len);
  *offset += column_len;
  return true;
}

}  // namespace

void EncodeTickValue(const TickValue& tick, std::string* dst) {
  if (dst == nullptr) {
    return;
  }
  // 各字段统一转为 uint64_t 位模式后按小端顺序写出，保证逐位无损。
  char buf[kTickValueSize];
  uint64_t volume_bits = 0;
  std::memcpy(&volume_bits, &tick.volume, sizeof(volume_bits));
  EncodeFixed64(buf, DoubleToBits(tick.price));
  EncodeFixed64(buf + 8, DoubleToBits(tick.bid));
  EncodeFixed64(buf + 16, DoubleToBits(tick.ask));
  EncodeFixed64(buf + 24, volume_bits);
  dst->append(buf, kTickValueSize);
}

std::string EncodeTickValue(const TickValue& tick) {
  std::string encoded;
  encoded.reserve(kTickValueSize);
  EncodeTickValue(tick, &encoded);
  return encoded;
}

Status DecodeTickValue(Slice encoded, TickValue* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("output is null");
  }
  if (encoded.size() != kTickValueSize) {
    return Status::Corruption("invalid tick value size");
  }
  // 先全部读入局部变量，校验通过后再一次性写回 *out。
  const char* data = encoded.data();
  const uint64_t price_bits = DecodeFixed64(data);
  const uint64_t bid_bits = DecodeFixed64(data + 8);
  const uint64_t ask_bits = DecodeFixed64(data + 16);
  const uint64_t volume_bits = DecodeFixed64(data + 24);
  TickValue decoded;
  std::memcpy(&decoded.price, &price_bits, sizeof(decoded.price));
  std::memcpy(&decoded.bid, &bid_bits, sizeof(decoded.bid));
  std::memcpy(&decoded.ask, &ask_bits, sizeof(decoded.ask));
  std::memcpy(&decoded.volume, &volume_bits, sizeof(decoded.volume));
  *out = decoded;
  return Status::OK();
}

TsBlockBuilder::TsBlockBuilder(Slice key_prefix) {
  if (!key_prefix.empty()) {
    prefix_.assign(key_prefix.data(), key_prefix.size());
  }
  eligible_ = prefix_.size() <= kMaxTsBlockPrefixSize;
}

bool TsBlockBuilder::TryAdd(const InternalKey& key, Slice value) {
  if (!eligible_) {
    return false;
  }
  if (entries_.size() >= kMaxTsBlockEntries) {
    eligible_ = false;
    return false;
  }
  TsKey ts_key;
  // 任一约束不满足即整块回退，后续条目不再接受。
  if (key.type != ValueType::kValue ||
      !DecodeTsKey(Slice(key.user_key), Slice(prefix_), &ts_key).ok() ||
      value.size() != kTickValueSize) {
    eligible_ = false;
    return false;
  }
  entries_.push_back(TsBlockEntry{key, value.ToString()});
  return true;
}

bool TsBlockBuilder::eligible() const {
  return eligible_ && !entries_.empty();
}

size_t TsBlockBuilder::entry_count() const { return entries_.size(); }

void TsBlockBuilder::Reset() {
  entries_.clear();
  eligible_ = prefix_.size() <= kMaxTsBlockPrefixSize;
}

Status TsBlockBuilder::Finish(std::string* output) const {
  if (output == nullptr) {
    return Status::InvalidArgument("output is null");
  }
  if (!eligible() || entries_.size() > kMaxTsBlockEntries) {
    return Status::InvalidArgument("block is not eligible");
  }
  if (prefix_.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("prefix too long");
  }

  // 逐条拆列：4 列无符号整数（symbol/bucket/ts_seq/internal_seq）走
  // Delta-of-Delta，3 列 double（price/bid/ask）走 Gorilla XOR，
  // 1 列 int64_t volume 走 GorillaInt64。
  DeltaOfDeltaEncoder symbol_encoder;
  DeltaOfDeltaEncoder bucket_encoder;
  DeltaOfDeltaEncoder ts_seq_encoder;
  DeltaOfDeltaEncoder internal_seq_encoder;
  GorillaDoubleEncoder price_encoder;
  GorillaDoubleEncoder bid_encoder;
  GorillaDoubleEncoder ask_encoder;
  GorillaInt64Encoder volume_encoder;

  for (const TsBlockEntry& entry : entries_) {
    TsKey ts_key;
    if (!DecodeTsKey(Slice(entry.key.user_key), Slice(prefix_), &ts_key).ok()) {
      return Status::Corruption("entry key no longer matches prefix");
    }
    TickValue tick;
    const Status status = DecodeTickValue(Slice(entry.value), &tick);
    if (!status.ok()) {
      return Status::Corruption(status.message());
    }
    symbol_encoder.Add(ts_key.symbol_id);
    bucket_encoder.Add(ts_key.bucket_ts_ns);
    ts_seq_encoder.Add(ts_key.seq);
    internal_seq_encoder.Add(entry.key.sequence);
    price_encoder.Add(tick.price);
    bid_encoder.Add(tick.bid);
    ask_encoder.Add(tick.ask);
    volume_encoder.Add(tick.volume);
  }

  // 在局部缓冲区完成全部编码，成功后再 swap 给调用方。
  std::string encoded;
  encoded.reserve(12 + prefix_.size() + entries_.size() * 8);
  AppendFixed32(&encoded, kTsBlockMagic);
  AppendFixed32(&encoded, static_cast<uint32_t>(entries_.size()));
  AppendFixed32(&encoded, static_cast<uint32_t>(prefix_.size()));
  encoded.append(prefix_);

  std::string column;
  symbol_encoder.Finish(&column);
  if (!AppendColumn(column, &encoded)) {
    return Status::InvalidArgument("column too large");
  }
  bucket_encoder.Finish(&column);
  if (!AppendColumn(column, &encoded)) {
    return Status::InvalidArgument("column too large");
  }
  ts_seq_encoder.Finish(&column);
  if (!AppendColumn(column, &encoded)) {
    return Status::InvalidArgument("column too large");
  }
  internal_seq_encoder.Finish(&column);
  if (!AppendColumn(column, &encoded)) {
    return Status::InvalidArgument("column too large");
  }
  price_encoder.Finish(&column);
  if (!AppendColumn(column, &encoded)) {
    return Status::InvalidArgument("column too large");
  }
  bid_encoder.Finish(&column);
  if (!AppendColumn(column, &encoded)) {
    return Status::InvalidArgument("column too large");
  }
  ask_encoder.Finish(&column);
  if (!AppendColumn(column, &encoded)) {
    return Status::InvalidArgument("column too large");
  }
  volume_encoder.Finish(&column);
  if (!AppendColumn(column, &encoded)) {
    return Status::InvalidArgument("column too large");
  }

  output->swap(encoded);
  return Status::OK();
}

Status TsBlockReader::Decode(Slice payload, std::vector<TsBlockEntry>* entries) {
  if (entries == nullptr) {
    return Status::InvalidArgument("output is null");
  }
  // 固定头部 12 字节：magic + entry_count + prefix_len。
  if (payload.size() < 12) {
    return Status::Corruption("truncated ts block header");
  }
  const char* data = payload.data();
  if (DecodeFixed32(data) != kTsBlockMagic) {
    return Status::Corruption("invalid ts block magic");
  }
  const uint32_t entry_count = DecodeFixed32(data + 4);
  if (entry_count == 0 || entry_count > kMaxTsBlockEntries) {
    return Status::Corruption("invalid ts block entry count");
  }
  const uint32_t prefix_len = DecodeFixed32(data + 8);
  if (prefix_len > kMaxTsBlockPrefixSize) {
    return Status::Corruption("ts block prefix exceeds limit");
  }
  size_t offset = 12;
  if (prefix_len > payload.size() - offset) {
    return Status::Corruption("truncated ts block prefix");
  }
  const Slice prefix(data + offset, prefix_len);
  offset += prefix_len;

  // 解码前校验总解码字节预算，防止 prefix_len * entry_count 乘法放大 OOM。
  const size_t per_entry_bytes =
      static_cast<size_t>(prefix_len) + kTsKeyFixedBodySize + kTickValueSize;
  if (entry_count > kMaxTsBlockDecodedBytes / per_entry_bytes) {
    return Status::Corruption("ts block decoded size exceeds limit");
  }

  // 依次读取 8 列，每列均校验长度边界。
  Slice columns[8];
  for (size_t i = 0; i < 8; ++i) {
    if (!ReadColumn(payload, &offset, &columns[i])) {
      return Status::Corruption("truncated ts block column");
    }
  }
  // 不允许尾随多余字节。
  if (offset != payload.size()) {
    return Status::Corruption("trailing bytes in ts block");
  }

  // 全部列按 entry_count 精确解码。
  std::vector<uint64_t> symbols;
  std::vector<uint64_t> buckets;
  std::vector<uint64_t> ts_seqs;
  std::vector<uint64_t> internal_seqs;
  std::vector<uint64_t> price_bits;
  std::vector<uint64_t> bid_bits;
  std::vector<uint64_t> ask_bits;
  std::vector<int64_t> volumes;
  Status status = DeltaOfDeltaDecoder::Decode(columns[0], entry_count, &symbols);
  if (!status.ok()) {
    return Status::Corruption(status.message());
  }
  status = DeltaOfDeltaDecoder::Decode(columns[1], entry_count, &buckets);
  if (!status.ok()) {
    return Status::Corruption(status.message());
  }
  status = DeltaOfDeltaDecoder::Decode(columns[2], entry_count, &ts_seqs);
  if (!status.ok()) {
    return Status::Corruption(status.message());
  }
  status =
      DeltaOfDeltaDecoder::Decode(columns[3], entry_count, &internal_seqs);
  if (!status.ok()) {
    return Status::Corruption(status.message());
  }
  status = GorillaDoubleDecoder::DecodeBits(columns[4], entry_count, &price_bits);
  if (!status.ok()) {
    return Status::Corruption(status.message());
  }
  status = GorillaDoubleDecoder::DecodeBits(columns[5], entry_count, &bid_bits);
  if (!status.ok()) {
    return Status::Corruption(status.message());
  }
  status = GorillaDoubleDecoder::DecodeBits(columns[6], entry_count, &ask_bits);
  if (!status.ok()) {
    return Status::Corruption(status.message());
  }
  status = GorillaInt64Decoder::Decode(columns[7], entry_count, &volumes);
  if (!status.ok()) {
    return Status::Corruption(status.message());
  }

  // 在局部容器还原全部记录，成功后再原子替换 *entries。
  std::vector<TsBlockEntry> decoded_entries;
  decoded_entries.reserve(entry_count);
  for (uint32_t i = 0; i < entry_count; ++i) {
    if (symbols[i] > std::numeric_limits<uint32_t>::max()) {
      return Status::Corruption("symbol id out of range");
    }
    TsKey ts_key;
    ts_key.symbol_id = static_cast<uint32_t>(symbols[i]);
    ts_key.bucket_ts_ns = buckets[i];
    ts_key.seq = ts_seqs[i];

    // 直接按位模式写出 TickValue，避免经 double 中转静默化 sNaN。
    char value_buf[kTickValueSize];
    EncodeFixed64(value_buf, price_bits[i]);
    EncodeFixed64(value_buf + 8, bid_bits[i]);
    EncodeFixed64(value_buf + 16, ask_bits[i]);
    uint64_t volume_bits = 0;
    std::memcpy(&volume_bits, &volumes[i], sizeof(volume_bits));
    EncodeFixed64(value_buf + 24, volume_bits);

    TsBlockEntry entry;
    entry.key.user_key = EncodeTsKey(prefix, ts_key);
    entry.key.sequence = internal_seqs[i];
    entry.key.type = ValueType::kValue;
    entry.value.assign(value_buf, kTickValueSize);
    decoded_entries.push_back(std::move(entry));
  }

  entries->swap(decoded_entries);
  return Status::OK();
}

}  // namespace raftkv
