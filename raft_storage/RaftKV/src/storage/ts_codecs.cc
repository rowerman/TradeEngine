#include "raftkv/storage/ts_codecs.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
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

}  // namespace raftkv
