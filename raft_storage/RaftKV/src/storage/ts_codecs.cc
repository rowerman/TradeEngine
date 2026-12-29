#include "raftkv/storage/ts_codecs.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace raftkv {

void BitWriter::WriteBit(bool bit) {
  // 从高位向低位逐位填充当前字节。
  current_byte_ = static_cast<uint8_t>((current_byte_ << 1) | (bit ? 1U : 0U));
  ++bit_count_;
  ++bit_size_;
  if (bit_count_ == 8) {
    buffer_.push_back(static_cast<char>(current_byte_));
    current_byte_ = 0;
    bit_count_ = 0;
  }
}

bool BitWriter::WriteBits(uint64_t value, int bit_count) {
  if (bit_count < 0 || bit_count > 64) {
    return false;
  }
  if (bit_count == 0) {
    return true;
  }
  // 64 位单独处理，全程避免 1ULL << 64 等非法移位。
  if (bit_count == 64) {
    for (int i = 63; i >= 0; --i) {
      WriteBit(((value >> i) & 1ULL) != 0);
    }
    return true;
  }
  for (int i = bit_count - 1; i >= 0; --i) {
    WriteBit(((value >> i) & 1ULL) != 0);
  }
  return true;
}

void BitWriter::Flush() {
  if (bit_count_ == 0) {
    return;
  }
  // 将当前字节左移到高位对齐，低位补 0。
  const uint8_t padded =
      static_cast<uint8_t>(current_byte_ << (8 - bit_count_));
  buffer_.push_back(static_cast<char>(padded));
  current_byte_ = 0;
  bit_count_ = 0;
}

void BitWriter::Reset() {
  buffer_.clear();
  current_byte_ = 0;
  bit_count_ = 0;
  bit_size_ = 0;
}

bool BitReader::ReadBit(bool* out) {
  if (out == nullptr || byte_pos_ >= data_.size()) {
    return false;
  }
  const unsigned char byte =
      static_cast<unsigned char>(data_.data()[byte_pos_]);
  // bit_pos_ 始终在 [0, 7]，位移量安全。
  const bool bit = ((byte >> (7 - bit_pos_)) & 1U) != 0;
  ++bit_pos_;
  if (bit_pos_ == 8) {
    bit_pos_ = 0;
    ++byte_pos_;
  }
  *out = bit;
  return true;
}

bool BitReader::ReadBits(int bit_count, uint64_t* out) {
  if (out == nullptr || bit_count < 0 || bit_count > 64) {
    return false;
  }
  if (bit_count == 0) {
    *out = 0;
    return true;
  }
  // 先校验剩余位数，失败时保证不消耗位流也不修改 *out。
  if (bits_remaining() < static_cast<size_t>(bit_count)) {
    return false;
  }
  uint64_t value = 0;
  for (int i = 0; i < bit_count; ++i) {
    const unsigned char byte =
        static_cast<unsigned char>(data_.data()[byte_pos_]);
    const uint64_t bit = (byte >> (7 - bit_pos_)) & 1U;
    value = (value << 1) | bit;
    ++bit_pos_;
    if (bit_pos_ == 8) {
      bit_pos_ = 0;
      ++byte_pos_;
    }
  }
  *out = value;
  return true;
}

size_t BitReader::bits_remaining() const {
  if (byte_pos_ >= data_.size()) {
    return 0;
  }
  const size_t rem_bytes = data_.size() - byte_pos_;
  const size_t kMaxSize = (std::numeric_limits<size_t>::max)();
  if (rem_bytes > kMaxSize / 8) {
    return kMaxSize;
  }
  return rem_bytes * 8 - static_cast<size_t>(bit_pos_);
}

bool BitReader::RemainingBitsAreZero() const {
  if (byte_pos_ >= data_.size()) {
    return true;
  }
  // 检查当前字节尚未读取的低位部分（bit_pos_ 语义为已读位数）。
  const unsigned char current =
      static_cast<unsigned char>(data_.data()[byte_pos_]);
  const unsigned int remaining_bits = 8U - static_cast<unsigned int>(bit_pos_);
  const unsigned int mask = (1U << remaining_bits) - 1U;
  if ((current & mask) != 0) {
    return false;
  }
  for (size_t i = byte_pos_ + 1; i < data_.size(); ++i) {
    if (data_.data()[i] != 0) {
      return false;
    }
  }
  return true;
}

void DeltaOfDeltaEncoder::Add(uint64_t value) {
  if (count_ == 0) {
    // 首个值直接写 64 位原始值。
    writer_.WriteBits(value, 64);
    prev_value_ = value;
    count_ = 1;
    return;
  }
  if (count_ == 1) {
    // 第二个值直接写 64 位无符号差值。
    const uint64_t delta = value - prev_value_;
    writer_.WriteBits(delta, 64);
    prev_delta_ = delta;
    prev_value_ = value;
    count_ = 2;
    return;
  }
  // 后续值采用模 2^64 无符号差值，再经 ZigZag 位变换编码。
  const uint64_t delta = value - prev_value_;
  const uint64_t dod = delta - prev_delta_;
  const uint64_t zz = ZigZagEncodeBits(dod);
  if (zz == 0) {
    // 0：复用上一次差值。
    writer_.WriteBit(false);
  } else if (zz <= 0x7FULL) {
    // 10 + 7 位。
    writer_.WriteBits(0x2ULL, 2);
    writer_.WriteBits(zz, 7);
  } else if (zz <= 0x1FFFULL) {
    // 110 + 13 位。
    writer_.WriteBits(0x6ULL, 3);
    writer_.WriteBits(zz, 13);
  } else if (zz <= 0x1FFFFULL) {
    // 1110 + 17 位。
    writer_.WriteBits(0xEULL, 4);
    writer_.WriteBits(zz, 17);
  } else {
    // 1111 + 64 位。
    writer_.WriteBits(0xFULL, 4);
    writer_.WriteBits(zz, 64);
  }
  prev_delta_ = delta;
  prev_value_ = value;
  ++count_;
}

void DeltaOfDeltaEncoder::Finish(std::string* output) {
  if (output == nullptr) {
    return;
  }
  writer_.Flush();
  output->assign(writer_.buffer());
}

void DeltaOfDeltaEncoder::Reset() {
  writer_.Reset();
  count_ = 0;
  prev_value_ = 0;
  prev_delta_ = 0;
}

Status DeltaOfDeltaDecoder::Decode(Slice encoded, size_t expected_count,
                                   std::vector<uint64_t>* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("output is null");
  }
  if (expected_count == 0) {
    if (!encoded.empty()) {
      return Status::Corruption("non-empty stream for zero count");
    }
    out->clear();
    return Status::OK();
  }
  // 每个序列至少需要 1 个（或 2 个）64 位原始值，提前拦截明显截断。
  const size_t min_bytes = expected_count == 1 ? 8 : 16;
  if (encoded.size() < min_bytes) {
    return Status::Corruption("truncated dod stream");
  }
  if (expected_count >= 3) {
    // 第 3 个起每个元素至少占 1 bit，按此给出精确字节下界。
    const size_t rem = expected_count - 2;
    const size_t min_extra_bytes = (rem / 8) + (rem % 8 != 0 ? 1 : 0);
    if (encoded.size() - 16 < min_extra_bytes) {
      return Status::Corruption("truncated dod stream");
    }
  }

  BitReader reader(encoded);
  std::vector<uint64_t> values;
  // 限制初始预分配，避免恶意大 expected_count 造成内存放大。
  const size_t initial_reserve =
      std::min(expected_count,
               std::min(values.max_size(),
                        std::max<size_t>(encoded.size(), 64)));
  values.reserve(initial_reserve);

  uint64_t value = 0;
  if (!reader.ReadBits(64, &value)) {
    return Status::Corruption("truncated dod stream");
  }
  values.push_back(value);
  uint64_t prev_value = value;
  uint64_t prev_delta = 0;

  for (size_t i = 1; i < expected_count; ++i) {
    uint64_t delta = 0;
    if (i == 1) {
      // 第二个值是 64 位无符号差值。
      if (!reader.ReadBits(64, &delta)) {
        return Status::Corruption("truncated dod stream");
      }
    } else {
      // 根据前缀解析 ZigZag 编码的 dod。
      bool bit = false;
      if (!reader.ReadBit(&bit)) {
        return Status::Corruption("truncated dod stream");
      }
      uint64_t zz = 0;
      if (bit) {
        bool second = false;
        if (!reader.ReadBit(&second)) {
          return Status::Corruption("truncated dod stream");
        }
        if (!second) {
          if (!reader.ReadBits(7, &zz)) {
            return Status::Corruption("truncated dod stream");
          }
        } else {
          bool third = false;
          if (!reader.ReadBit(&third)) {
            return Status::Corruption("truncated dod stream");
          }
          if (!third) {
            if (!reader.ReadBits(13, &zz)) {
              return Status::Corruption("truncated dod stream");
            }
          } else {
            bool fourth = false;
            if (!reader.ReadBit(&fourth)) {
              return Status::Corruption("truncated dod stream");
            }
            if (!fourth) {
              if (!reader.ReadBits(17, &zz)) {
                return Status::Corruption("truncated dod stream");
              }
            } else if (!reader.ReadBits(64, &zz)) {
              return Status::Corruption("truncated dod stream");
            }
          }
        }
      }
      const uint64_t dod = ZigZagDecodeBits(zz);
      delta = prev_delta + dod;
    }
    value = prev_value + delta;
    values.push_back(value);
    prev_delta = delta;
    prev_value = value;
  }

  // 仅允许最后一个字节内不足 8 位的零填充。
  if (reader.bits_remaining() >= 8) {
    return Status::Corruption("trailing bytes in dod stream");
  }
  if (!reader.RemainingBitsAreZero()) {
    return Status::Corruption("non-zero padding bits in dod stream");
  }
  out->swap(values);
  return Status::OK();
}

namespace {

// 可移植 64 位前导零计数；输入为 0 时返回 64。
size_t CountLeadingZeros64(uint64_t value) {
  if (value == 0) {
    return 64;
  }
  size_t zeros = 0;
  for (int i = 63; i >= 0; --i) {
    if (((value >> i) & 1ULL) != 0) {
      break;
    }
    ++zeros;
  }
  return zeros;
}

// 可移植 64 位尾随零计数；输入为 0 时返回 64。
size_t CountTrailingZeros64(uint64_t value) {
  if (value == 0) {
    return 64;
  }
  size_t zeros = 0;
  while (((value >> zeros) & 1ULL) == 0) {
    ++zeros;
  }
  return zeros;
}

// 通过 memcpy 将 double 位模式转换为 uint64_t，避免 UB。
static_assert(sizeof(double) == sizeof(uint64_t),
              "Gorilla codec requires 64-bit double");
uint64_t DoubleToBits(double value) {
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

// 通过 memcpy 将 uint64_t 位模式还原为 double，避免 UB。
double BitsToDouble(uint64_t bits) {
  double value = 0.0;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

}  // namespace

void GorillaDoubleEncoder::Add(double value) {
  AddBits(DoubleToBits(value));
}

void GorillaDoubleEncoder::AddBits(uint64_t bits) {
  if (count_ == 0) {
    // 首个值直接写 64 位原始位模式。
    writer_.WriteBits(bits, 64);
    prev_bits_ = bits;
    count_ = 1;
    return;
  }
  const uint64_t xor_val = bits ^ prev_bits_;
  if (xor_val == 0) {
    // 完全相同：仅写 1 位控制位 0。
    writer_.WriteBit(false);
    ++count_;
    return;
  }
  // 存在差异：写控制位 1，并按 Gorilla XOR 规则编码有效位窗口。
  writer_.WriteBit(true);
  const uint32_t raw_leading =
      static_cast<uint32_t>(CountLeadingZeros64(xor_val));
  const uint32_t trailing =
      static_cast<uint32_t>(CountTrailingZeros64(xor_val));
  // 前导零限制在 5 位可表示范围 [0, 31]。
  const uint32_t clamped_leading = std::min<uint32_t>(raw_leading, 31U);
  if (has_prev_window_ && raw_leading >= prev_leading_ &&
      trailing >= prev_trailing_) {
    // 复用上一次窗口：控制位 10 + 窗口内 meaningful_bits 位。
    writer_.WriteBit(false);
    const int meaningful_bits =
        64 - static_cast<int>(prev_leading_) -
        static_cast<int>(prev_trailing_);
    writer_.WriteBits(xor_val >> prev_trailing_, meaningful_bits);
  } else {
    // 建立新窗口：控制位 11 + 5 位前导零 + 6 位长度减一 + 有效位。
    writer_.WriteBit(true);
    const int meaningful_len =
        64 - static_cast<int>(clamped_leading) -
        static_cast<int>(trailing);
    writer_.WriteBits(clamped_leading, 5);
    writer_.WriteBits(static_cast<uint64_t>(meaningful_len - 1), 6);
    writer_.WriteBits(xor_val >> trailing, meaningful_len);
    prev_leading_ = clamped_leading;
    prev_trailing_ = trailing;
    has_prev_window_ = true;
  }
  prev_bits_ = bits;
  ++count_;
}

void GorillaDoubleEncoder::Finish(std::string* output) {
  if (output == nullptr) {
    return;
  }
  writer_.Flush();
  output->assign(writer_.buffer());
}

void GorillaDoubleEncoder::Reset() {
  writer_.Reset();
  count_ = 0;
  prev_bits_ = 0;
  prev_leading_ = 0;
  prev_trailing_ = 0;
  has_prev_window_ = false;
}

Status GorillaDoubleDecoder::DecodeBits(Slice encoded, size_t expected_count,
                                        std::vector<uint64_t>* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("output is null");
  }
  if (expected_count == 0) {
    if (!encoded.empty()) {
      return Status::Corruption("non-empty stream for zero count");
    }
    out->clear();
    return Status::OK();
  }
  // 首个值占 8 字节；后续每个值至少占 1 位，据此做精确字节下界校验。
  if (encoded.size() < 8) {
    return Status::Corruption("truncated gorilla stream");
  }
  if (expected_count >= 2) {
    const size_t rem = expected_count - 1;
    const size_t min_extra_bytes = (rem / 8) + (rem % 8 != 0 ? 1 : 0);
    if (encoded.size() - 8 < min_extra_bytes) {
      return Status::Corruption("truncated gorilla stream");
    }
  }

  BitReader reader(encoded);
  std::vector<uint64_t> values;
  // 限制预分配容量，防止恶意超大 expected_count 引发内存放大。
  const size_t initial_reserve =
      std::min(expected_count,
               std::min(values.max_size(),
                        std::max<size_t>(encoded.size(), 64)));
  values.reserve(initial_reserve);

  uint64_t prev_value = 0;
  if (!reader.ReadBits(64, &prev_value)) {
    return Status::Corruption("truncated gorilla stream");
  }
  values.push_back(prev_value);

  uint32_t prev_leading = 0;
  uint32_t prev_trailing = 0;
  bool has_prev_window = false;

  for (size_t i = 1; i < expected_count; ++i) {
    bool xor_bit = false;
    if (!reader.ReadBit(&xor_bit)) {
      return Status::Corruption("truncated gorilla stream");
    }
    uint64_t value = prev_value;
    if (xor_bit) {
      bool new_window = false;
      if (!reader.ReadBit(&new_window)) {
        return Status::Corruption("truncated gorilla stream");
      }
      uint64_t field = 0;
      uint64_t meaningful_bits = 0;
      uint32_t leading = 0;
      uint32_t trailing = 0;
      if (new_window) {
        // 新窗口：读取 5 位 leading 与 6 位长度减一。
        uint64_t leading_bits = 0;
        uint64_t len_minus_1 = 0;
        if (!reader.ReadBits(5, &leading_bits) ||
            !reader.ReadBits(6, &len_minus_1)) {
          return Status::Corruption("truncated gorilla stream");
        }
        leading = static_cast<uint32_t>(leading_bits);
        meaningful_bits = len_minus_1 + 1;
        // leading + meaningful 不得超过 64，防止 trailing 下溢。
        if (static_cast<uint64_t>(leading) + meaningful_bits > 64) {
          return Status::Corruption("invalid gorilla window");
        }
        trailing = 64 - leading - static_cast<uint32_t>(meaningful_bits);
        if (!reader.ReadBits(static_cast<int>(meaningful_bits), &field)) {
          return Status::Corruption("truncated gorilla stream");
        }
        prev_leading = leading;
        prev_trailing = trailing;
        has_prev_window = true;
      } else {
        // 复用窗口：必须已存在前序窗口。
        if (!has_prev_window) {
          return Status::Corruption("gorilla reuse window without previous");
        }
        leading = prev_leading;
        trailing = prev_trailing;
        meaningful_bits = 64 - leading - trailing;
        if (!reader.ReadBits(static_cast<int>(meaningful_bits), &field)) {
          return Status::Corruption("truncated gorilla stream");
        }
      }
      // trailing 已保证在 [0, 63]，左移安全。
      value = prev_value ^ (field << trailing);
    }
    values.push_back(value);
    prev_value = value;
  }

  // 只允许最后一个字节内不足 8 位的零填充。
  if (reader.bits_remaining() >= 8 || !reader.RemainingBitsAreZero()) {
    return Status::Corruption("invalid gorilla padding");
  }
  out->swap(values);
  return Status::OK();
}

Status GorillaDoubleDecoder::Decode(Slice encoded, size_t expected_count,
                                    std::vector<double>* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("output is null");
  }
  std::vector<uint64_t> bits;
  const Status status = DecodeBits(encoded, expected_count, &bits);
  if (!status.ok()) {
    return status;
  }
  std::vector<double> values;
  values.reserve(bits.size());
  for (uint64_t item : bits) {
    values.push_back(BitsToDouble(item));
  }
  out->swap(values);
  return Status::OK();
}

void GorillaInt64Encoder::Add(int64_t value) {
  // 复用 GorillaDoubleEncoder 的无损位模式编码路径。
  static_assert(sizeof(int64_t) == sizeof(uint64_t),
                "Gorilla codec requires 64-bit int64_t");
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  encoder_.Add(bits);
}

void GorillaInt64Encoder::Finish(std::string* output) {
  encoder_.Finish(output);
}

void GorillaInt64Encoder::Reset() {
  encoder_.Reset();
}

Status GorillaInt64Decoder::Decode(Slice encoded, size_t expected_count,
                                   std::vector<int64_t>* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("output is null");
  }
  std::vector<uint64_t> bits;
  const Status status = DeltaOfDeltaDecoder::Decode(encoded, expected_count,
                                                    &bits);
  if (!status.ok()) {
    return status;
  }
  // 仅在解码成功后构造输出并原子替换，失败时不修改 *out。
  std::vector<int64_t> values;
  values.reserve(bits.size());
  for (uint64_t item : bits) {
    int64_t value = 0;
    std::memcpy(&value, &item, sizeof(value));
    values.push_back(value);
  }
  out->swap(values);
  return Status::OK();
}

}  // namespace raftkv
