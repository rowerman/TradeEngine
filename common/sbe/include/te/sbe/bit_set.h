#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include <te/sbe/endian.h>
#include <te/sbe/fixed_block.h>
#include <te/sbe/status.h>

namespace te::sbe {

namespace detail {

template <typename StorageType>
[[nodiscard]] constexpr StorageType BitSetMask(std::size_t bit) noexcept {
    return static_cast<StorageType>(std::uint64_t{1} << bit);
}

}  // namespace detail

template <std::size_t Bits, Endianness Order = Endianness::kLittle>
class ConstBitSetView {
    static_assert(Bits == 8 || Bits == 16 || Bits == 32 || Bits == 64,
                  "BitSetView requires Bits to be 8, 16, 32, or 64");

public:
    using StorageType = typename detail::UnsignedOfSize<Bits / 8>::type;

    static constexpr std::size_t kBits = Bits;
    static constexpr std::size_t kBytes = Bits / 8;

    constexpr ConstBitSetView() noexcept = default;

    // Precondition: bytes.size() >= kBytes. Use TryCreate for checked construction.
    explicit constexpr ConstBitSetView(std::span<const std::byte> bytes) noexcept
        : data_(bytes.data()) {}

    // Precondition: data points to at least kBytes readable bytes.
    explicit constexpr ConstBitSetView(const std::byte* data) noexcept : data_(data) {}

    [[nodiscard]] constexpr const std::byte* Data() const noexcept { return data_; }

    [[nodiscard]] StorageType Raw() const noexcept {
        return LoadUnaligned<StorageType, Order>(data_);
    }

    template <std::size_t Bit>
    [[nodiscard]] bool Test() const noexcept {
        static_assert(Bit < Bits, "BitSetView bit index out of range");
        return (Raw() & detail::BitSetMask<StorageType>(Bit)) != StorageType{0};
    }

    [[nodiscard]] bool Any() const noexcept { return Raw() != StorageType{0}; }
    [[nodiscard]] bool None() const noexcept { return Raw() == StorageType{0}; }
    [[nodiscard]] bool All() const noexcept {
        return Raw() == std::numeric_limits<StorageType>::max();
    }

    [[nodiscard]] CodecStatus TryTest(std::size_t bit, bool* out) const noexcept {
        if (data_ == nullptr || out == nullptr || bit >= Bits) {
            return CodecStatus::kInvalidLength;
        }
        *out = (Raw() & detail::BitSetMask<StorageType>(bit)) != StorageType{0};
        return CodecStatus::kOk;
    }

    [[nodiscard]] static CodecStatus TryCreate(std::span<const std::byte> bytes,
                                               ConstBitSetView* out) noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (bytes.size() < kBytes) {
            return CodecStatus::kTruncated;
        }
        *out = ConstBitSetView{bytes.first(kBytes)};
        return CodecStatus::kOk;
    }

    [[nodiscard]] static CodecStatus TryCreate(const std::byte* data, std::size_t len,
                                               ConstBitSetView* out) noexcept {
        if (out == nullptr || data == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (len < kBytes) {
            return CodecStatus::kTruncated;
        }
        *out = ConstBitSetView{data};
        return CodecStatus::kOk;
    }

private:
    const std::byte* data_{nullptr};
};

template <std::size_t Bits, Endianness Order = Endianness::kLittle>
class BitSetView : public ConstBitSetView<Bits, Order> {
    using Base = ConstBitSetView<Bits, Order>;

public:
    using StorageType = typename Base::StorageType;

    static constexpr std::size_t kBits = Base::kBits;
    static constexpr std::size_t kBytes = Base::kBytes;

    constexpr BitSetView() noexcept = default;

    // Precondition: bytes.size() >= kBytes. Use TryCreate for checked construction.
    explicit constexpr BitSetView(std::span<std::byte> bytes) noexcept
        : Base(std::span<const std::byte>{bytes}), data_(bytes.data()) {}

    // Precondition: data points to at least kBytes writable bytes.
    explicit constexpr BitSetView(std::byte* data) noexcept : Base(data), data_(data) {}

    [[nodiscard]] constexpr std::byte* MutableData() noexcept { return data_; }
    [[nodiscard]] constexpr const std::byte* MutableData() const noexcept { return data_; }

    void SetRaw(StorageType bits) noexcept {
        StoreUnaligned<StorageType, Order>(data_, bits);
    }

    template <std::size_t Bit>
    void Set(bool value = true) noexcept {
        static_assert(Bit < Bits, "BitSetView bit index out of range");
        ApplyBit(Bit, value);
    }

    template <std::size_t Bit>
    void Reset() noexcept {
        static_assert(Bit < Bits, "BitSetView bit index out of range");
        ApplyBit(Bit, false);
    }

    void Clear() noexcept { SetRaw(StorageType{0}); }

    [[nodiscard]] CodecStatus TrySet(std::size_t bit, bool value = true) noexcept {
        if (data_ == nullptr || bit >= Bits) {
            return CodecStatus::kInvalidLength;
        }
        ApplyBit(bit, value);
        return CodecStatus::kOk;
    }

    [[nodiscard]] static CodecStatus TryCreate(std::span<std::byte> bytes,
                                               BitSetView* out) noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (bytes.size() < kBytes) {
            return CodecStatus::kTruncated;
        }
        *out = BitSetView{bytes.first(kBytes)};
        return CodecStatus::kOk;
    }

    [[nodiscard]] static CodecStatus TryCreate(std::byte* data, std::size_t len,
                                               BitSetView* out) noexcept {
        if (out == nullptr || data == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (len < kBytes) {
            return CodecStatus::kTruncated;
        }
        *out = BitSetView{data};
        return CodecStatus::kOk;
    }

private:
    void ApplyBit(std::size_t bit, bool value) noexcept {
        const StorageType mask = detail::BitSetMask<StorageType>(bit);
        const StorageType raw = this->Raw();
        SetRaw(value ? static_cast<StorageType>(raw | mask)
                     : static_cast<StorageType>(raw & static_cast<StorageType>(~mask)));
    }

    std::byte* data_{nullptr};
};

// Zero-copy view for non-versioned bitset fields; for fields with since_version > 0,
// use ReadBitSetRaw so older messages return the default value instead of padding bytes.
template <std::size_t Bits, Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus ReadBitSet(const FixedBlockReader<Order>& block,
                                     std::size_t offset,
                                     ConstBitSetView<Bits, Order>* out) noexcept {
    if (out == nullptr) {
        return CodecStatus::kInvalidLength;
    }
    std::span<const std::byte> bytes{};
    const CodecStatus status =
        block.ReadBytes(offset, ConstBitSetView<Bits, Order>::kBytes, &bytes);
    if (status != CodecStatus::kOk) {
        return status;
    }
    *out = ConstBitSetView<Bits, Order>{bytes};
    return CodecStatus::kOk;
}

template <std::size_t Bits, Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus ReadBitSet(const DecoderCursor<Order>& cursor,
                                     std::size_t offset,
                                     ConstBitSetView<Bits, Order>* out) noexcept {
    if (out == nullptr || !cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    return ReadBitSet<Bits, Order>(cursor.CurrentBlock(), offset, out);
}

template <std::size_t Bits, Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus ReadBitSetRaw(
    const FixedBlockReader<Order>& block, std::size_t offset,
    std::uint16_t since_version,
    typename ConstBitSetView<Bits, Order>::StorageType default_value,
    typename ConstBitSetView<Bits, Order>::StorageType* out) noexcept {
    if (out == nullptr) {
        return CodecStatus::kInvalidLength;
    }
    return block.template ReadScalar<
        typename ConstBitSetView<Bits, Order>::StorageType>(
        offset, since_version, default_value, out);
}

template <std::size_t Bits, Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus ReadBitSetRaw(
    const DecoderCursor<Order>& cursor, std::size_t offset,
    std::uint16_t since_version,
    typename ConstBitSetView<Bits, Order>::StorageType default_value,
    typename ConstBitSetView<Bits, Order>::StorageType* out) noexcept {
    if (!cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    return ReadBitSetRaw<Bits, Order>(cursor.CurrentBlock(), offset,
                                      since_version, default_value, out);
}

template <std::size_t Bits, Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus WriteBitSet(FixedBlockWriter<Order>& block,
                                      std::size_t offset,
                                      const ConstBitSetView<Bits, Order>& view) noexcept {
    return block.template WriteScalar<typename ConstBitSetView<Bits, Order>::StorageType>(
        offset, view.Raw());
}

template <std::size_t Bits, Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus WriteBitSet(
    FixedBlockWriter<Order>& block, std::size_t offset,
    typename ConstBitSetView<Bits, Order>::StorageType raw) noexcept {
    return block.template WriteScalar<typename ConstBitSetView<Bits, Order>::StorageType>(
        offset, raw);
}

template <std::size_t Bits, Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus WriteBitSet(EncoderCursor<Order>& cursor, std::size_t offset,
                                      const ConstBitSetView<Bits, Order>& view) noexcept {
    if (!cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    FixedBlockWriter<Order> block = cursor.CurrentBlock();
    return WriteBitSet<Bits, Order>(block, offset, view);
}

template <std::size_t Bits, Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus WriteBitSet(
    EncoderCursor<Order>& cursor, std::size_t offset,
    typename ConstBitSetView<Bits, Order>::StorageType raw) noexcept {
    if (!cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    FixedBlockWriter<Order> block = cursor.CurrentBlock();
    return WriteBitSet<Bits, Order>(block, offset, raw);
}

}  // namespace te::sbe
