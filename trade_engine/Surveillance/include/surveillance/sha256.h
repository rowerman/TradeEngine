#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>

namespace surveillance::sha256 {

// FIPS 180-4 / RFC 6234 SHA-256 digest bytes (big-endian byte order).
using Digest = std::array<std::uint8_t, 32>;

// Incremental, zero-dependency SHA-256 hasher.
// Final() does not mutate internal state, so repeated Final() calls without
// Reset() return the same digest and Reset() cleanly starts a new message.
class Sha256 {
 public:
  Sha256() noexcept { Reset(); }

  void Reset() noexcept {
    state_ = kInitialState;
    buffer_.fill(0);
    buffer_len_ = 0;
    total_bytes_ = 0;
  }

  void Update(const void* data, std::size_t size) noexcept {
    if (size == 0) {
      return;
    }
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    total_bytes_ += size;
    std::size_t offset = 0;
    if (buffer_len_ > 0) {
      const std::size_t take = std::min(size, kBlockSize - buffer_len_);
      std::memcpy(buffer_.data() + buffer_len_, bytes, take);
      buffer_len_ += take;
      offset += take;
      if (buffer_len_ == kBlockSize) {
        Transform(state_, buffer_.data());
        buffer_len_ = 0;
      }
    }
    while (offset + kBlockSize <= size) {
      Transform(state_, bytes + offset);
      offset += kBlockSize;
    }
    if (offset < size) {
      const std::size_t remaining = size - offset;
      std::memcpy(buffer_.data(), bytes + offset, remaining);
      buffer_len_ = remaining;
    }
  }

  void Update(std::span<const std::uint8_t> data) noexcept {
    if (!data.empty()) {
      Update(data.data(), data.size());
    }
  }

  Digest Final() noexcept {
    std::array<std::uint32_t, 8> state = state_;
    std::array<std::uint8_t, kBlockSize> block = buffer_;
    std::size_t len = buffer_len_;
    block[len] = 0x80u;
    ++len;
    if (len > kBlockSize - 8) {
      for (std::size_t i = len; i < kBlockSize; ++i) {
        block[i] = 0;
      }
      Transform(state, block.data());
      block.fill(0);
    } else {
      for (std::size_t i = len; i < kBlockSize - 8; ++i) {
        block[i] = 0;
      }
    }
    const std::uint64_t bit_len = total_bytes_ * 8;
    for (std::size_t i = 0; i < 8; ++i) {
      block[kBlockSize - 8 + i] =
          static_cast<std::uint8_t>((bit_len >> (56 - 8 * i)) & 0xFFu);
    }
    Transform(state, block.data());

    Digest out{};
    for (std::size_t i = 0; i < 8; ++i) {
      out[i * 4] = static_cast<std::uint8_t>((state[i] >> 24) & 0xFFu);
      out[i * 4 + 1] = static_cast<std::uint8_t>((state[i] >> 16) & 0xFFu);
      out[i * 4 + 2] = static_cast<std::uint8_t>((state[i] >> 8) & 0xFFu);
      out[i * 4 + 3] = static_cast<std::uint8_t>(state[i] & 0xFFu);
    }
    return out;
  }

 private:
  static constexpr std::size_t kBlockSize = 64;

  static constexpr std::array<std::uint32_t, 8> kInitialState{
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};

  static constexpr std::array<std::uint32_t, 64> kRoundConstants{
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
      0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
      0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
      0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
      0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
      0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
      0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
      0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
      0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
      0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

  static void Transform(std::array<std::uint32_t, 8>& state,
                        const std::uint8_t* block) noexcept {
    std::array<std::uint32_t, 64> w{};
    for (std::size_t i = 0; i < 16; ++i) {
      w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) |
             (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
             (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
             static_cast<std::uint32_t>(block[i * 4 + 3]);
    }
    for (std::size_t i = 16; i < 64; ++i) {
      const std::uint32_t s0 = std::rotr(w[i - 15], 7) ^
                               std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const std::uint32_t s1 =
          std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    std::uint32_t a = state[0];
    std::uint32_t b = state[1];
    std::uint32_t c = state[2];
    std::uint32_t d = state[3];
    std::uint32_t e = state[4];
    std::uint32_t f = state[5];
    std::uint32_t g = state[6];
    std::uint32_t h = state[7];

    for (std::size_t i = 0; i < 64; ++i) {
      const std::uint32_t big_sigma1 =
          std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
      const std::uint32_t choose = (e & f) ^ (~e & g);
      const std::uint32_t temp1 =
          h + big_sigma1 + choose + kRoundConstants[i] + w[i];
      const std::uint32_t big_sigma0 =
          std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
      const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = big_sigma0 + majority;

      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }

  std::array<std::uint32_t, 8> state_{};
  std::array<std::uint8_t, kBlockSize> buffer_{};
  std::size_t buffer_len_{0};
  std::uint64_t total_bytes_{0};
};

inline Digest Sha256Digest(const void* data, std::size_t size) noexcept {
  Sha256 hasher;
  hasher.Update(data, size);
  return hasher.Final();
}

inline Digest Sha256Digest(std::string_view text) noexcept {
  return Sha256Digest(text.data(), text.size());
}

inline std::string ToHex(const Digest& digest) {
  static constexpr char kHexDigits[] = "0123456789abcdef";
  std::string out;
  out.resize(digest.size() * 2);
  for (std::size_t i = 0; i < digest.size(); ++i) {
    out[i * 2] = kHexDigits[(digest[i] >> 4) & 0x0Fu];
    out[i * 2 + 1] = kHexDigits[digest[i] & 0x0Fu];
  }
  return out;
}

}  // namespace surveillance::sha256
