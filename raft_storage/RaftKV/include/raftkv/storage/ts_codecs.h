#ifndef RAFTKV_STORAGE_TS_CODECS_H_
#define RAFTKV_STORAGE_TS_CODECS_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "raftkv/common/slice.h"
#include "raftkv/common/status.h"

namespace raftkv {

// MSB-first 位流写入器；所有位移操作均避免未定义行为。
class BitWriter {
 public:
  // 写入单个比特。
  void WriteBit(bool bit);

  // 写入 value 的低 bit_count 位；bit_count 非法（不在 [0, 64]）返回 false。
  bool WriteBits(uint64_t value, int bit_count);

  // 用 0 补齐最后一个未满字节并输出到内部缓冲区。
  void Flush();

  // 清空缓冲区与位状态。
  void Reset();

  // 返回已写入（含补齐）的字节流。
  const std::string& buffer() const { return buffer_; }

  // 返回已写入的逻辑比特数（不含补齐位）。
  size_t bit_size() const { return bit_size_; }

 private:
  std::string buffer_;
  uint8_t current_byte_ = 0;
  int bit_count_ = 0;
  size_t bit_size_ = 0;
};

// MSB-first 位流读取器；读取失败时不修改输出参数。
class BitReader {
 public:
  // 在 data 上构造读取器；data 必须比读取器存活更久。
  explicit BitReader(Slice data) : data_(data) {}

  // 读取单个比特；out 为空或位不足返回 false。
  bool ReadBit(bool* out);

  // 读取 bit_count 位；out 为空、位数越界或位不足返回 false 且不修改 *out。
  bool ReadBits(int bit_count, uint64_t* out);

  // 返回尚未读取的比特数（含填充位）。
  size_t bits_remaining() const;

  // 检查当前字节剩余位及后续字节是否全为 0。
  bool RemainingBitsAreZero() const;

 private:
  Slice data_;
  size_t byte_pos_ = 0;
  int bit_pos_ = 0;
};

// 纯无符号 ZigZag 编码：将 64 位补码位模式映射为紧凑无符号数。
inline uint64_t ZigZagEncodeBits(uint64_t bits) {
  return (bits << 1) ^ (uint64_t{0} - (bits >> 63));
}

// 纯无符号 ZigZag 解码：ZigZagEncodeBits 的逆变换。
inline uint64_t ZigZagDecodeBits(uint64_t zz) {
  return (zz >> 1) ^ (uint64_t{0} - (zz & 1ULL));
}

// Delta-of-Delta 编码器；差值采用 uint64_t 模 2^64 无符号运算。
class DeltaOfDeltaEncoder {
 public:
  // 追加一个值到编码流。
  void Add(uint64_t value);

  // 将补齐后的位流覆盖写入 output；output 为空时安全返回。
  // 连续重复调用 Finish() 幂等；若需继续 Add() 须先调用 Reset()。
  void Finish(std::string* output);

  // 返回已追加的值数量。
  size_t count() const { return count_; }

  // 清空编码状态以便复用。
  void Reset();

 private:
  BitWriter writer_;
  size_t count_ = 0;
  uint64_t prev_value_ = 0;
  uint64_t prev_delta_ = 0;
};

// Delta-of-Delta 解码器。
class DeltaOfDeltaDecoder {
 public:
  // 按 expected_count 解码完整编码流；失败时不修改 *out。
  static Status Decode(Slice encoded, size_t expected_count,
                       std::vector<uint64_t>* out);
};

// Gorilla XOR 浮点编码器（按 uint64_t 位模式编码，不内嵌元素计数）。
class GorillaDoubleEncoder {
 public:
  // 追加一个 double 值（通过位模式拷贝）。
  void Add(double value);

  // 追加一个原始 64 位位模式。
  void AddBits(uint64_t bits);

  // 将补齐后的位流覆盖写入 output；连续调用幂等。
  // 若需继续 Add() 须先调用 Reset()。
  void Finish(std::string* output);

  // 返回已追加的值数量。
  size_t count() const { return count_; }

  // 清空编码状态以便复用。
  void Reset();

 private:
  BitWriter writer_;
  size_t count_ = 0;
  uint64_t prev_bits_ = 0;
  uint32_t prev_leading_ = 0;
  uint32_t prev_trailing_ = 0;
  bool has_prev_window_ = false;
};

// Gorilla XOR 浮点解码器（严格按位模式还原 double）。
class GorillaDoubleDecoder {
 public:
  // 按 expected_count 解码为 double 序列；失败时不修改 *out。
  static Status Decode(Slice encoded, size_t expected_count,
                       std::vector<double>* out);

  // 按 expected_count 解码为原始 64 位位模式；失败时不修改 *out。
  static Status DecodeBits(Slice encoded, size_t expected_count,
                           std::vector<uint64_t>* out);
};

// 定点 int64_t 时间序列编码器；直接复用 DeltaOfDeltaEncoder。
class GorillaInt64Encoder {
 public:
  // 追加一个 int64_t 值（按位模式无损转换）。
  void Add(int64_t value);

  // 将补齐后的位流覆盖写入 output；连续调用幂等。
  // 若需继续 Add() 须先调用 Reset()。
  void Finish(std::string* output);

  // 返回已追加的值数量。
  size_t count() const { return encoder_.count(); }

  // 清空编码状态以便复用。
  void Reset();

 private:
  DeltaOfDeltaEncoder encoder_;
};

// 定点 int64_t 时间序列解码器；直接复用 DeltaOfDeltaDecoder。
class GorillaInt64Decoder {
 public:
  // 按 expected_count 解码为 int64_t 序列；失败时不修改 *out。
  static Status Decode(Slice encoded, size_t expected_count,
                       std::vector<int64_t>* out);
};

}  // namespace raftkv

#endif  // RAFTKV_STORAGE_TS_CODECS_H_
