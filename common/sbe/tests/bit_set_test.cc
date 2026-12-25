#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <type_traits>

#include <te/sbe/bit_set.h>

namespace {

int g_failures = 0;

void Check(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        std::fprintf(stderr, "%s:%d: check failed: %s\n", file, line, expression);
        ++g_failures;
    }
}

}  // namespace

#define CHECK(...) Check(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__, __FILE__, __LINE__)

namespace {

using te::sbe::BitSetView;
using te::sbe::CodecStatus;
using te::sbe::ConstBitSetView;
using te::sbe::DecoderCursor;
using te::sbe::EncoderCursor;
using te::sbe::Endianness;
using te::sbe::FixedBlockReader;
using te::sbe::FixedBlockWriter;
using te::sbe::ReadBitSet;
using te::sbe::WriteBitSet;

constexpr std::byte kSentinel{0xA5};
constexpr std::size_t kSizeMax = std::numeric_limits<std::size_t>::max();

void CheckSentinelOutside(const std::byte* data, std::size_t size, std::size_t begin,
                          std::size_t len) {
    for (std::size_t i = 0; i < size; ++i) {
        if (i < begin || i >= begin + len) {
            CHECK(data[i] == kSentinel);
        }
    }
}

template <std::size_t Bits, typename ExpectedStorage>
void CheckWidthStatics() {
    using ConstView = ConstBitSetView<Bits>;
    using View = BitSetView<Bits>;

    static_assert(View::kBits == Bits);
    static_assert(View::kBytes == Bits / 8);
    static_assert(std::is_same_v<typename View::StorageType, ExpectedStorage>);
    static_assert(std::is_same_v<typename ConstView::StorageType, ExpectedStorage>);
    static_assert(ConstView::kBits == Bits);
    static_assert(ConstView::kBytes == Bits / 8);

    CHECK(View::kBits == Bits);
    CHECK(View::kBytes == Bits / 8);
    CHECK(sizeof(ExpectedStorage) == Bits / 8);
}

void CheckExplicitByteLayouts() {
    {
        std::array<std::byte, 1> bytes{};
        BitSetView<8, Endianness::kLittle> little{bytes};
        BitSetView<8, Endianness::kBig> big{bytes};
        little.SetRaw(std::uint8_t{0xA5});
        CHECK(bytes[0] == std::byte{0xA5});
        CHECK(little.Raw() == 0xA5);
        CHECK(big.Raw() == 0xA5);
    }
    {
        std::array<std::byte, 2> le{};
        BitSetView<16, Endianness::kLittle> view{le};
        view.SetRaw(std::uint16_t{0x1234});
        CHECK(le[0] == std::byte{0x34});
        CHECK(le[1] == std::byte{0x12});
        CHECK(view.Raw() == 0x1234);

        std::array<std::byte, 2> be{};
        BitSetView<16, Endianness::kBig> be_view{be};
        be_view.SetRaw(std::uint16_t{0x1234});
        CHECK(be[0] == std::byte{0x12});
        CHECK(be[1] == std::byte{0x34});
        CHECK(be_view.Raw() == 0x1234);
    }
    {
        std::array<std::byte, 4> le{};
        BitSetView<32, Endianness::kLittle> view{le};
        view.SetRaw(std::uint32_t{0x12345678});
        CHECK(le[0] == std::byte{0x78});
        CHECK(le[1] == std::byte{0x56});
        CHECK(le[2] == std::byte{0x34});
        CHECK(le[3] == std::byte{0x12});
        CHECK(view.Raw() == 0x12345678U);

        std::array<std::byte, 4> be{};
        BitSetView<32, Endianness::kBig> be_view{be};
        be_view.SetRaw(std::uint32_t{0x12345678});
        CHECK(be[0] == std::byte{0x12});
        CHECK(be[1] == std::byte{0x34});
        CHECK(be[2] == std::byte{0x56});
        CHECK(be[3] == std::byte{0x78});
        CHECK(be_view.Raw() == 0x12345678U);
    }
    {
        std::array<std::byte, 8> le{};
        BitSetView<64, Endianness::kLittle> view{le};
        view.SetRaw(std::uint64_t{0x0123456789ABCDEFULL});
        CHECK(le[0] == std::byte{0xEF});
        CHECK(le[1] == std::byte{0xCD});
        CHECK(le[2] == std::byte{0xAB});
        CHECK(le[3] == std::byte{0x89});
        CHECK(le[4] == std::byte{0x67});
        CHECK(le[5] == std::byte{0x45});
        CHECK(le[6] == std::byte{0x23});
        CHECK(le[7] == std::byte{0x01});
        CHECK(view.Raw() == 0x0123456789ABCDEFULL);

        std::array<std::byte, 8> be{};
        BitSetView<64, Endianness::kBig> be_view{be};
        be_view.SetRaw(std::uint64_t{0x0123456789ABCDEFULL});
        CHECK(be[0] == std::byte{0x01});
        CHECK(be[1] == std::byte{0x23});
        CHECK(be[2] == std::byte{0x45});
        CHECK(be[3] == std::byte{0x67});
        CHECK(be[4] == std::byte{0x89});
        CHECK(be[5] == std::byte{0xAB});
        CHECK(be[6] == std::byte{0xCD});
        CHECK(be[7] == std::byte{0xEF});
        CHECK(be_view.Raw() == 0x0123456789ABCDEFULL);
    }
}

template <std::size_t Bits>
void CheckEndiannessConsistency() {
    using LEView = BitSetView<Bits, Endianness::kLittle>;
    using BEView = BitSetView<Bits, Endianness::kBig>;
    using StorageType = typename LEView::StorageType;

    constexpr StorageType kPattern = static_cast<StorageType>(0xA5A5A5A5A5A5A5A5ULL);
    std::array<std::byte, LEView::kBytes> le_bytes{};
    std::array<std::byte, BEView::kBytes> be_bytes{};
    LEView le{le_bytes};
    BEView be{be_bytes};
    le.SetRaw(kPattern);
    be.SetRaw(kPattern);

    CHECK(le.Raw() == kPattern);
    CHECK(be.Raw() == kPattern);
    for (std::size_t i = 0; i < LEView::kBytes; ++i) {
        CHECK(le_bytes[i] == be_bytes[LEView::kBytes - 1 - i]);
    }
    for (std::size_t bit = 0; bit < Bits; ++bit) {
        bool le_bit = false;
        bool be_bit = false;
        CHECK(le.TryTest(bit, &le_bit) == CodecStatus::kOk);
        CHECK(be.TryTest(bit, &be_bit) == CodecStatus::kOk);
        const bool expected =
            (kPattern & static_cast<StorageType>(StorageType{1} << bit)) != StorageType{0};
        CHECK(le_bit == expected);
        CHECK(be_bit == expected);
    }
}

template <std::size_t Bits, Endianness Order>
void CheckCrossByteFlags() {
    using View = BitSetView<Bits, Order>;
    using StorageType = typename View::StorageType;

    std::array<std::byte, View::kBytes> buffer{};
    View view{buffer};
    view.Clear();

    view.template Set<Bits - 1>();
    CHECK(view.template Test<Bits - 1>());
    CHECK(view.Raw() == static_cast<StorageType>(StorageType{1} << (Bits - 1)));
    view.template Reset<Bits - 1>();
    CHECK(!view.template Test<Bits - 1>());

    if constexpr (Bits >= 16) {
        view.template Set<7>();
        CHECK(view.template Test<7>());
        CHECK(!view.template Test<6>());
        CHECK(!view.template Test<8>());
        CHECK(view.Raw() == static_cast<StorageType>(StorageType{1} << 7));

        view.template Set<8>();
        CHECK(view.template Test<7>());
        CHECK(view.template Test<8>());
        CHECK(view.Raw() == static_cast<StorageType>((StorageType{1} << 7) |
                                                    (StorageType{1} << 8)));
        view.template Reset<7>();
        CHECK(!view.template Test<7>());
        CHECK(view.template Test<8>());
        CHECK(view.Raw() == static_cast<StorageType>(StorageType{1} << 8));
        view.Clear();
    }

    if constexpr (Bits >= 32) {
        view.template Set<15>();
        view.template Set<16>();
        CHECK(view.template Test<15>());
        CHECK(view.template Test<16>());
        view.template Reset<15>();
        CHECK(!view.template Test<15>());
        CHECK(view.template Test<16>());
        view.Clear();
    }

    if constexpr (Bits >= 64) {
        view.template Set<31>();
        view.template Set<32>();
        view.template Set<63>();
        CHECK(view.template Test<31>());
        CHECK(view.template Test<32>());
        CHECK(view.template Test<63>());
        CHECK(view.Raw() ==
              static_cast<StorageType>((StorageType{1} << 31) | (StorageType{1} << 32) |
                                       (StorageType{1} << 63)));
        view.template Reset<63>();
        CHECK(!view.template Test<63>());
        CHECK(view.template Test<31>());
        CHECK(view.template Test<32>());
        view.Clear();
    }
}

template <std::size_t Bits, Endianness Order>
void CheckCoreOperations() {
    using View = BitSetView<Bits, Order>;
    using ConstView = ConstBitSetView<Bits, Order>;
    using StorageType = typename View::StorageType;
    constexpr StorageType kAll = static_cast<StorageType>(~StorageType{0});

    std::array<std::byte, View::kBytes> buffer{};
    View view{buffer};

    view.Clear();
    CHECK(view.Raw() == StorageType{0});
    CHECK(view.None());
    CHECK(!view.Any());
    CHECK(!view.All());

    view.SetRaw(kAll);
    CHECK(view.Raw() == kAll);
    CHECK(view.All());
    CHECK(view.Any());
    CHECK(!view.None());

    view.Clear();
    CHECK(view.None());
    view.template Set<0>();
    CHECK(view.template Test<0>());
    CHECK(view.Any());
    CHECK(!view.All());
    view.template Set<0>(false);
    CHECK(!view.template Test<0>());
    CHECK(view.None());
    view.template Set<1>(true);
    CHECK(view.template Test<1>());
    view.template Reset<1>();
    CHECK(!view.template Test<1>());
    CHECK(view.None());

    view.template Set<0>();
    const ConstView from_span{std::span<const std::byte>{buffer}};
    const ConstView from_ptr{buffer.data()};
    const ConstView& as_const = view;
    CHECK(from_span.Raw() == view.Raw());
    CHECK(from_ptr.Raw() == view.Raw());
    CHECK(as_const.Raw() == view.Raw());
    CHECK(from_span.template Test<0>());
    CHECK(from_span.Any());
    CHECK(!from_span.All());
    CHECK(from_span.Data() == buffer.data());
    CHECK(view.MutableData() == buffer.data());
    const View& const_view = view;
    CHECK(const_view.MutableData() == buffer.data());
}

template <std::size_t Bits, Endianness Order>
void CheckRuntimeBitsAndBounds() {
    using View = BitSetView<Bits, Order>;
    using StorageType = typename View::StorageType;

    std::array<std::byte, View::kBytes> buffer{};
    buffer.fill(std::byte{0xFF});
    View view{buffer};
    view.Clear();

    for (std::size_t bit = 0; bit < Bits; ++bit) {
        CHECK(view.TrySet(bit) == CodecStatus::kOk);
        bool out = false;
        CHECK(view.TryTest(bit, &out) == CodecStatus::kOk);
        CHECK(out);
        CHECK(view.Raw() == static_cast<StorageType>(StorageType{1} << bit));

        CHECK(view.TrySet(bit, false) == CodecStatus::kOk);
        CHECK(view.TryTest(bit, &out) == CodecStatus::kOk);
        CHECK(!out);
        CHECK(view.None());
    }

    view.Clear();
    CHECK(view.TrySet(0, true) == CodecStatus::kOk);
    CHECK(view.TrySet(Bits - 1, true) == CodecStatus::kOk);
    const StorageType before = view.Raw();
    CHECK(view.TrySet(Bits, true) == CodecStatus::kInvalidLength);
    CHECK(view.TrySet(Bits + 17, false) == CodecStatus::kInvalidLength);
    CHECK(view.TrySet(kSizeMax, true) == CodecStatus::kInvalidLength);
    CHECK(view.Raw() == before);

    bool sentinel = true;
    CHECK(view.TryTest(Bits, &sentinel) == CodecStatus::kInvalidLength);
    CHECK(sentinel);
    CHECK(view.TryTest(Bits + 3, &sentinel) == CodecStatus::kInvalidLength);
    CHECK(sentinel);
    CHECK(view.TryTest(kSizeMax, &sentinel) == CodecStatus::kInvalidLength);
    CHECK(sentinel);
    CHECK(view.TryTest(0, nullptr) == CodecStatus::kInvalidLength);
}

template <std::size_t Bits, Endianness Order>
void CheckFactories() {
    using View = BitSetView<Bits, Order>;
    using ConstView = ConstBitSetView<Bits, Order>;

    std::array<std::byte, 16> buffer{};
    buffer.fill(kSentinel);

    ConstView cview{};
    CHECK(ConstView::TryCreate(std::span<const std::byte>{buffer}.first(View::kBytes - 1),
                               &cview) == CodecStatus::kTruncated);
    CHECK(cview.Data() == nullptr);
    CHECK(ConstView::TryCreate(std::span<const std::byte>{buffer}.first(View::kBytes),
                               &cview) == CodecStatus::kOk);
    CHECK(cview.Data() == buffer.data());
    CHECK(ConstView::TryCreate(std::span<const std::byte>{buffer}, nullptr) ==
          CodecStatus::kInvalidLength);
    CHECK(ConstView::TryCreate(buffer.data(), View::kBytes - 1, &cview) ==
          CodecStatus::kTruncated);
    CHECK(ConstView::TryCreate(buffer.data(), View::kBytes, &cview) == CodecStatus::kOk);
    CHECK(ConstView::TryCreate(nullptr, View::kBytes, &cview) ==
          CodecStatus::kInvalidLength);

    View view{};
    CHECK(View::TryCreate(std::span<std::byte>{buffer}.first(View::kBytes - 1), &view) ==
          CodecStatus::kTruncated);
    CHECK(view.MutableData() == nullptr);
    CHECK(View::TryCreate(std::span<std::byte>{buffer}.first(View::kBytes), &view) ==
          CodecStatus::kOk);
    CHECK(view.MutableData() == buffer.data());
    CHECK(View::TryCreate(std::span<std::byte>{buffer}, nullptr) ==
          CodecStatus::kInvalidLength);
    CHECK(View::TryCreate(buffer.data(), View::kBytes - 1, &view) ==
          CodecStatus::kTruncated);
    CHECK(View::TryCreate(buffer.data(), View::kBytes, &view) == CodecStatus::kOk);
    CHECK(View::TryCreate(nullptr, View::kBytes, &view) == CodecStatus::kInvalidLength);
}

template <Endianness Order>
void CheckUnalignedAccess() {
    constexpr std::size_t kOffsets[] = {1, 3, 7};
    for (const std::size_t offset : kOffsets) {
        {
            std::array<std::byte, 32> buffer{};
            buffer.fill(kSentinel);
            BitSetView<8, Order> view{std::span<std::byte>{buffer}.subspan(offset, 1)};
            view.SetRaw(std::uint8_t{0xA5});
            CHECK(view.Raw() == 0xA5);
            CHECK(buffer[offset] == std::byte{0xA5});
            CheckSentinelOutside(buffer.data(), buffer.size(), offset, 1);
        }
        {
            std::array<std::byte, 32> buffer{};
            buffer.fill(kSentinel);
            BitSetView<16, Order> view{std::span<std::byte>{buffer}.subspan(offset, 2)};
            view.Clear();
            view.template Set<7>();
            view.template Set<8>();
            CHECK(view.Raw() == 0x0180);
            CHECK(view.template Test<7>());
            CHECK(view.template Test<8>());
            if constexpr (Order == Endianness::kLittle) {
                CHECK(buffer[offset] == std::byte{0x80});
                CHECK(buffer[offset + 1] == std::byte{0x01});
            } else {
                CHECK(buffer[offset] == std::byte{0x01});
                CHECK(buffer[offset + 1] == std::byte{0x80});
            }
            CheckSentinelOutside(buffer.data(), buffer.size(), offset, 2);
        }
        {
            std::array<std::byte, 32> buffer{};
            buffer.fill(kSentinel);
            BitSetView<32, Order> view{std::span<std::byte>{buffer}.subspan(offset, 4)};
            view.SetRaw(std::uint32_t{0x80010000U});
            CHECK(view.Raw() == 0x80010000U);
            CHECK(view.template Test<31>());
            CHECK(view.template Test<16>());
            if constexpr (Order == Endianness::kLittle) {
                CHECK(buffer[offset] == std::byte{0x00});
                CHECK(buffer[offset + 1] == std::byte{0x00});
                CHECK(buffer[offset + 2] == std::byte{0x01});
                CHECK(buffer[offset + 3] == std::byte{0x80});
            } else {
                CHECK(buffer[offset] == std::byte{0x80});
                CHECK(buffer[offset + 1] == std::byte{0x01});
                CHECK(buffer[offset + 2] == std::byte{0x00});
                CHECK(buffer[offset + 3] == std::byte{0x00});
            }
            CheckSentinelOutside(buffer.data(), buffer.size(), offset, 4);
        }
        {
            std::array<std::byte, 32> buffer{};
            buffer.fill(kSentinel);
            BitSetView<64, Order> view{std::span<std::byte>{buffer}.subspan(offset, 8)};
            view.SetRaw(std::uint64_t{0x8000000100000001ULL});
            CHECK(view.Raw() == 0x8000000100000001ULL);
            CHECK(view.template Test<63>());
            CHECK(view.template Test<32>());
            CHECK(view.template Test<0>());
            if constexpr (Order == Endianness::kLittle) {
                CHECK(buffer[offset] == std::byte{0x01});
                CHECK(buffer[offset + 1] == std::byte{0x00});
                CHECK(buffer[offset + 2] == std::byte{0x00});
                CHECK(buffer[offset + 3] == std::byte{0x00});
                CHECK(buffer[offset + 4] == std::byte{0x01});
                CHECK(buffer[offset + 5] == std::byte{0x00});
                CHECK(buffer[offset + 6] == std::byte{0x00});
                CHECK(buffer[offset + 7] == std::byte{0x80});
            } else {
                CHECK(buffer[offset] == std::byte{0x80});
                CHECK(buffer[offset + 1] == std::byte{0x00});
                CHECK(buffer[offset + 2] == std::byte{0x00});
                CHECK(buffer[offset + 3] == std::byte{0x01});
                CHECK(buffer[offset + 4] == std::byte{0x00});
                CHECK(buffer[offset + 5] == std::byte{0x00});
                CHECK(buffer[offset + 6] == std::byte{0x00});
                CHECK(buffer[offset + 7] == std::byte{0x01});
            }
            CheckSentinelOutside(buffer.data(), buffer.size(), offset, 8);
        }
    }
}

template <Endianness Order>
void CheckFixedBlockIntegration() {
    constexpr std::size_t kBlockStart = 2;
    constexpr std::size_t kBlockLen = 24;

    std::array<std::byte, 40> buffer{};
    buffer.fill(kSentinel);

    FixedBlockWriter<Order> writer{
        std::span<std::byte>{buffer.data() + kBlockStart, kBlockLen}};
    writer.ZeroFill();
    const FixedBlockReader<Order> reader{writer.Bytes()};

    CHECK(WriteBitSet<16, Order>(writer, 0, std::uint16_t{0x0180}) == CodecStatus::kOk);
    ConstBitSetView<16, Order> view16{};
    CHECK(ReadBitSet<16, Order>(reader, 0, &view16) == CodecStatus::kOk);
    CHECK(view16.Raw() == 0x0180);
    CHECK(view16.template Test<7>());
    CHECK(view16.template Test<8>());
    if constexpr (Order == Endianness::kLittle) {
        CHECK(buffer[kBlockStart] == std::byte{0x80});
        CHECK(buffer[kBlockStart + 1] == std::byte{0x01});
    } else {
        CHECK(buffer[kBlockStart] == std::byte{0x01});
        CHECK(buffer[kBlockStart + 1] == std::byte{0x80});
    }

    std::array<std::byte, 2> flags{};
    BitSetView<16, Order> flags_view{flags};
    flags_view.template Set<1>();
    flags_view.template Set<8>();
    CHECK(WriteBitSet<16, Order>(writer, 4, flags_view) == CodecStatus::kOk);
    CHECK(ReadBitSet<16, Order>(reader, 4, &view16) == CodecStatus::kOk);
    CHECK(view16.Raw() == flags_view.Raw());

    BitSetView<32, Order> in_place{writer.Bytes().subspan(8, 4)};
    in_place.SetRaw(std::uint32_t{0x80000001U});
    ConstBitSetView<32, Order> view32{};
    CHECK(ReadBitSet<32, Order>(reader, 8, &view32) == CodecStatus::kOk);
    CHECK(view32.Raw() == 0x80000001U);
    CHECK(view32.template Test<31>());
    CHECK(view32.template Test<0>());

    // Bounds checks leave the block untouched.
    const auto block_before = writer.Bytes();
    std::array<std::byte, 24> snapshot{};
    for (std::size_t i = 0; i < kBlockLen; ++i) {
        snapshot[i] = block_before[i];
    }
    CHECK(ReadBitSet<16, Order>(reader, kBlockLen - 1, &view16) ==
          CodecStatus::kTruncated);
    CHECK(ReadBitSet<16, Order>(reader, kBlockLen, &view16) == CodecStatus::kTruncated);
    CHECK(ReadBitSet<16, Order>(reader, kSizeMax, &view16) == CodecStatus::kTruncated);
    CHECK(ReadBitSet<16, Order>(reader, 0, nullptr) == CodecStatus::kInvalidLength);
    CHECK(WriteBitSet<16, Order>(writer, kBlockLen - 1, std::uint16_t{0xFFFF}) ==
          CodecStatus::kOverflow);
    CHECK(WriteBitSet<16, Order>(writer, kBlockLen, std::uint16_t{0xFFFF}) ==
          CodecStatus::kOverflow);
    CHECK(WriteBitSet<16, Order>(writer, kSizeMax, std::uint16_t{0xFFFF}) ==
          CodecStatus::kOverflow);
    CHECK(WriteBitSet<64, Order>(writer, 17, std::uint64_t{0}) == CodecStatus::kOverflow);
    for (std::size_t i = 0; i < kBlockLen; ++i) {
        CHECK(writer.Bytes()[i] == snapshot[i]);
    }
    for (std::size_t i = 0; i < kBlockStart; ++i) {
        CHECK(buffer[i] == kSentinel);
    }
    for (std::size_t i = kBlockStart + kBlockLen; i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }
}

template <Endianness Order>
void CheckCursorIntegration() {
    constexpr std::size_t kBlockLen = 24;
    std::array<std::byte, kBlockLen> block{};
    block.fill(kSentinel);

    // EncoderCursor path.
    {
        EncoderCursor<Order> enc{block};
        CHECK(WriteBitSet<8, Order>(enc, 0, std::uint8_t{0xA5}) ==
              CodecStatus::kInvalidLength);
        CHECK(WriteBitSet<16, Order>(enc, 0, std::uint16_t{0x0180}) ==
              CodecStatus::kInvalidLength);
        CHECK(enc.EnterBlock(kBlockLen, true) == CodecStatus::kOk);
        CHECK(WriteBitSet<8, Order>(enc, 0, std::uint8_t{0xA5}) == CodecStatus::kOk);
        std::array<std::byte, 1> src{};
        BitSetView<8, Order> src_view{src};
        src_view.template Set<0>();
        src_view.template Set<2>();
        CHECK(WriteBitSet<8, Order>(enc, 1, src_view) == CodecStatus::kOk);
        CHECK(WriteBitSet<16, Order>(enc, 2, std::uint16_t{0x0180}) == CodecStatus::kOk);
        CHECK(WriteBitSet<16, Order>(enc, kBlockLen - 1, std::uint16_t{0xFFFF}) ==
              CodecStatus::kOverflow);
        CHECK(WriteBitSet<16, Order>(enc, kSizeMax, std::uint16_t{0xFFFF}) ==
              CodecStatus::kOverflow);
        CHECK(enc.FinishBlock() == CodecStatus::kOk);
    }
    CHECK(block[0] == std::byte{0xA5});
    CHECK(block[1] == std::byte{0x05});
    if constexpr (Order == Endianness::kLittle) {
        CHECK(block[2] == std::byte{0x80});
        CHECK(block[3] == std::byte{0x01});
    } else {
        CHECK(block[2] == std::byte{0x01});
        CHECK(block[3] == std::byte{0x80});
    }

    // DecoderCursor path.
    DecoderCursor<Order> dec{std::span<const std::byte>{block}};
    ConstBitSetView<16, Order> view16{};
    CHECK(ReadBitSet<16, Order>(dec, 2, &view16) == CodecStatus::kInvalidLength);
    CHECK(dec.EnterBlock(kBlockLen, 0) == CodecStatus::kOk);
    CHECK(ReadBitSet<16, Order>(dec, 2, &view16) == CodecStatus::kOk);
    CHECK(view16.Raw() == 0x0180);
    CHECK(view16.template Test<7>());
    CHECK(view16.template Test<8>());

    ConstBitSetView<8, Order> view8{};
    CHECK(ReadBitSet<8, Order>(dec, 1, &view8) == CodecStatus::kOk);
    CHECK(view8.Raw() == 0x05);
    CHECK(view8.template Test<0>());
    CHECK(view8.template Test<2>());
    CHECK(!view8.template Test<1>());

    CHECK(ReadBitSet<16, Order>(dec, kBlockLen - 1, &view16) == CodecStatus::kTruncated);
    CHECK(ReadBitSet<16, Order>(dec, kSizeMax, &view16) == CodecStatus::kTruncated);
    CHECK(ReadBitSet<16, Order>(dec, 2, nullptr) == CodecStatus::kInvalidLength);
    CHECK(dec.FinishBlock() == CodecStatus::kOk);
    CHECK(ReadBitSet<16, Order>(dec, 2, &view16) == CodecStatus::kInvalidLength);
}

}  // namespace

int main() {
    // Compile-time bounds: BitSetView<Bits>::Test<Bits>(), Set<Bits>(), and
    // Reset<Bits>() are rejected by static_assert(Bit < Bits, ...). Negative
    // compile tests are intentionally kept out of this runtime binary; verify
    // them with a standalone translation unit.
    CheckWidthStatics<8, std::uint8_t>();
    CheckWidthStatics<16, std::uint16_t>();
    CheckWidthStatics<32, std::uint32_t>();
    CheckWidthStatics<64, std::uint64_t>();

    CheckExplicitByteLayouts();
    CheckEndiannessConsistency<8>();
    CheckEndiannessConsistency<16>();
    CheckEndiannessConsistency<32>();
    CheckEndiannessConsistency<64>();

    CheckCrossByteFlags<8, Endianness::kLittle>();
    CheckCrossByteFlags<8, Endianness::kBig>();
    CheckCrossByteFlags<16, Endianness::kLittle>();
    CheckCrossByteFlags<16, Endianness::kBig>();
    CheckCrossByteFlags<32, Endianness::kLittle>();
    CheckCrossByteFlags<32, Endianness::kBig>();
    CheckCrossByteFlags<64, Endianness::kLittle>();
    CheckCrossByteFlags<64, Endianness::kBig>();

    CheckCoreOperations<8, Endianness::kLittle>();
    CheckCoreOperations<8, Endianness::kBig>();
    CheckCoreOperations<16, Endianness::kLittle>();
    CheckCoreOperations<16, Endianness::kBig>();
    CheckCoreOperations<32, Endianness::kLittle>();
    CheckCoreOperations<32, Endianness::kBig>();
    CheckCoreOperations<64, Endianness::kLittle>();
    CheckCoreOperations<64, Endianness::kBig>();

    CheckRuntimeBitsAndBounds<8, Endianness::kLittle>();
    CheckRuntimeBitsAndBounds<8, Endianness::kBig>();
    CheckRuntimeBitsAndBounds<16, Endianness::kLittle>();
    CheckRuntimeBitsAndBounds<16, Endianness::kBig>();
    CheckRuntimeBitsAndBounds<32, Endianness::kLittle>();
    CheckRuntimeBitsAndBounds<32, Endianness::kBig>();
    CheckRuntimeBitsAndBounds<64, Endianness::kLittle>();
    CheckRuntimeBitsAndBounds<64, Endianness::kBig>();

    CheckFactories<8, Endianness::kLittle>();
    CheckFactories<8, Endianness::kBig>();
    CheckFactories<16, Endianness::kLittle>();
    CheckFactories<16, Endianness::kBig>();
    CheckFactories<32, Endianness::kLittle>();
    CheckFactories<32, Endianness::kBig>();
    CheckFactories<64, Endianness::kLittle>();
    CheckFactories<64, Endianness::kBig>();

    CheckUnalignedAccess<Endianness::kLittle>();
    CheckUnalignedAccess<Endianness::kBig>();

    CheckFixedBlockIntegration<Endianness::kLittle>();
    CheckFixedBlockIntegration<Endianness::kBig>();

    CheckCursorIntegration<Endianness::kLittle>();
    CheckCursorIntegration<Endianness::kBig>();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
