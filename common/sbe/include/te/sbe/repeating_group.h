#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>

#include <te/sbe/endian.h>
#include <te/sbe/fixed_block.h>
#include <te/sbe/status.h>

namespace te::sbe {

inline constexpr std::size_t kDefaultMaxGroupDepth = 8;
inline constexpr std::uint16_t kDefaultMaxGroupCount = 4096;

struct GroupHeader {
    std::uint16_t block_length{0};
    std::uint16_t num_in_group{0};

    static constexpr std::size_t kEncodedBytes = 4;
    static constexpr std::size_t kBlockLengthOffset = 0;
    static constexpr std::size_t kNumInGroupOffset = 2;
};

static_assert(sizeof(GroupHeader) == GroupHeader::kEncodedBytes,
              "GroupHeader must be exactly 4 bytes");
static_assert(std::is_standard_layout_v<GroupHeader>,
              "GroupHeader must be standard layout");

template <Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus EncodeGroupHeader(const GroupHeader& header,
                                            std::span<std::byte> out) noexcept {
    if (out.size() < GroupHeader::kEncodedBytes) {
        return CodecStatus::kOverflow;
    }
    std::byte* dst = out.data();
    StoreUnaligned<std::uint16_t, Order>(dst + GroupHeader::kBlockLengthOffset,
                                         header.block_length);
    StoreUnaligned<std::uint16_t, Order>(dst + GroupHeader::kNumInGroupOffset,
                                         header.num_in_group);
    return CodecStatus::kOk;
}

template <Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus DecodeGroupHeader(std::span<const std::byte> in,
                                            GroupHeader* out) noexcept {
    if (out == nullptr) {
        return CodecStatus::kInvalidLength;
    }
    if (in.size() < GroupHeader::kEncodedBytes) {
        return CodecStatus::kTruncated;
    }
    const std::byte* src = in.data();
    GroupHeader decoded{};
    decoded.block_length = LoadUnaligned<std::uint16_t, Order>(
        src + GroupHeader::kBlockLengthOffset);
    decoded.num_in_group = LoadUnaligned<std::uint16_t, Order>(
        src + GroupHeader::kNumInGroupOffset);
    *out = decoded;
    return CodecStatus::kOk;
}

// Flat fixed-size group reader. The group body is validated as a whole with a
// 64-bit product check so items can be indexed in O(1) or skipped in O(1).
template <Endianness Order = Endianness::kLittle>
class FlatRepeatingGroupReader {
public:
    // Pass MessageHeader::version explicitly as acting_version when decoding versioned groups.
    explicit FlatRepeatingGroupReader(
        DecoderCursor<Order>& cursor,
        std::uint16_t max_group_count = kDefaultMaxGroupCount,
        std::uint16_t acting_version = 0) noexcept
        : cursor_(&cursor),
          max_group_count_(max_group_count),
          acting_version_(acting_version) {}

    [[nodiscard]] CodecStatus Begin() noexcept {
        if (active_) {
            return CodecStatus::kInvalidLength;
        }
        if (cursor_ == nullptr || cursor_->IsInBlock()) {
            return CodecStatus::kInvalidLength;
        }

        GroupHeader header{};
        const CodecStatus decode_status =
            DecodeGroupHeader<Order>(cursor_->RemainingSpan(), &header);
        if (decode_status != CodecStatus::kOk) {
            return decode_status;
        }
        if (header.num_in_group > max_group_count_) {
            return CodecStatus::kGroupCountOverflow;
        }
        if (header.num_in_group > 0 && header.block_length == 0) {
            return CodecStatus::kInvalidLength;
        }

        const std::size_t remaining_after_header =
            cursor_->Remaining() - GroupHeader::kEncodedBytes;
        const std::uint64_t body_bytes =
            static_cast<std::uint64_t>(header.num_in_group) *
            static_cast<std::uint64_t>(header.block_length);
        if (body_bytes > static_cast<std::uint64_t>(remaining_after_header)) {
            return CodecStatus::kTruncated;
        }

        const CodecStatus advance_status =
            cursor_->Advance(GroupHeader::kEncodedBytes);
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }

        header_ = header;
        total_body_ = static_cast<std::size_t>(body_bytes);
        body_ = cursor_->RemainingSpan().first(total_body_);
        index_ = 0;
        active_ = true;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus Next(FixedBlockReader<Order>* out) noexcept {
        if (!active_ || out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (index_ >= header_.num_in_group) {
            return CodecStatus::kInvalidLength;
        }
        const std::size_t offset = ItemOffset(index_);
        const CodecStatus advance_status = cursor_->Advance(header_.block_length);
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }
        *out = FixedBlockReader<Order>{
            body_.subspan(offset, header_.block_length), acting_version_};
        ++index_;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus ItemAt(std::uint16_t index,
                                     FixedBlockReader<Order>* out) const noexcept {
        if (!active_ || out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (index >= header_.num_in_group) {
            return CodecStatus::kInvalidLength;
        }
        *out = FixedBlockReader<Order>{
            body_.subspan(ItemOffset(index), header_.block_length), acting_version_};
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus SkipAll() noexcept {
        if (!active_) {
            return CodecStatus::kInvalidLength;
        }
        const std::size_t remaining = total_body_ - ItemOffset(index_);
        const CodecStatus advance_status = cursor_->Advance(remaining);
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }
        index_ = header_.num_in_group;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus Finish() noexcept {
        if (!active_) {
            return CodecStatus::kInvalidLength;
        }
        const std::size_t remaining = total_body_ - ItemOffset(index_);
        const CodecStatus advance_status = cursor_->Advance(remaining);
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }
        index_ = header_.num_in_group;
        active_ = false;
        return CodecStatus::kOk;
    }

    [[nodiscard]] bool IsActive() const noexcept { return active_; }
    [[nodiscard]] std::uint16_t NumInGroup() const noexcept {
        return header_.num_in_group;
    }
    [[nodiscard]] std::uint16_t BlockLength() const noexcept {
        return header_.block_length;
    }
    [[nodiscard]] std::uint16_t Count() const noexcept { return index_; }

private:
    [[nodiscard]] std::size_t ItemOffset(std::uint16_t index) const noexcept {
        return static_cast<std::size_t>(
            static_cast<std::uint64_t>(index) *
            static_cast<std::uint64_t>(header_.block_length));
    }

    DecoderCursor<Order>* cursor_{nullptr};
    std::uint16_t max_group_count_{kDefaultMaxGroupCount};
    std::uint16_t acting_version_{0};
    GroupHeader header_{};
    std::span<const std::byte> body_{};
    std::size_t total_body_{0};
    std::uint16_t index_{0};
    bool active_{false};
};

// Nested / variable-length group reader. Items are walked strictly in stream
// order; no body pre-multiplication is performed. Depth is tracked per reader
// via the enclosing_depth_ handed down by EnterNestedGroup. Nested groups may
// use block_length == 0 with num_in_group > 0 for items that carry only
// nested groups or VarData; such items are still bounded by max_group_count.
template <Endianness Order = Endianness::kLittle>
class NestedRepeatingGroupReader {
public:
    NestedRepeatingGroupReader() noexcept = default;
    NestedRepeatingGroupReader(const NestedRepeatingGroupReader&) = delete;
    NestedRepeatingGroupReader& operator=(const NestedRepeatingGroupReader&) = delete;
    NestedRepeatingGroupReader(NestedRepeatingGroupReader&&) = delete;
    NestedRepeatingGroupReader& operator=(NestedRepeatingGroupReader&&) = delete;

    // Pass MessageHeader::version explicitly as acting_version when decoding versioned groups.
    NestedRepeatingGroupReader(
        DecoderCursor<Order>& cursor,
        std::size_t enclosing_depth = 0,
        std::size_t max_depth = kDefaultMaxGroupDepth,
        std::uint16_t max_group_count = kDefaultMaxGroupCount,
        std::uint16_t acting_version = 0) noexcept
        : cursor_(&cursor),
          enclosing_depth_(enclosing_depth),
          max_depth_(max_depth),
          max_group_count_(max_group_count),
          acting_version_(acting_version) {}

    [[nodiscard]] CodecStatus Begin() noexcept {
        if (active_) {
            return CodecStatus::kInvalidLength;
        }
        if (cursor_ == nullptr || cursor_->IsInBlock()) {
            return CodecStatus::kInvalidLength;
        }
        if (enclosing_depth_ >= max_depth_) {
            return CodecStatus::kMaxDepthExceeded;
        }

        GroupHeader header{};
        const CodecStatus decode_status =
            DecodeGroupHeader<Order>(cursor_->RemainingSpan(), &header);
        if (decode_status != CodecStatus::kOk) {
            return decode_status;
        }
        if (header.num_in_group > max_group_count_) {
            return CodecStatus::kGroupCountOverflow;
        }

        const CodecStatus advance_status =
            cursor_->Advance(GroupHeader::kEncodedBytes);
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }

        header_ = header;
        depth_ = enclosing_depth_ + 1;
        index_ = 0;
        child_open_ = false;
        active_ = true;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus Next(FixedBlockReader<Order>* out) noexcept {
        if (!active_) {
            return CodecStatus::kInvalidLength;
        }
        if (child_open_) {
            return CodecStatus::kInvalidLength;
        }
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (index_ >= header_.num_in_group) {
            return CodecStatus::kInvalidLength;
        }
        if (cursor_ == nullptr || cursor_->IsInBlock()) {
            return CodecStatus::kInvalidLength;
        }
        if (cursor_->Remaining() < header_.block_length) {
            return CodecStatus::kTruncated;
        }

        *out = FixedBlockReader<Order>{
            cursor_->RemainingSpan().first(header_.block_length), acting_version_};
        const CodecStatus advance_status =
            cursor_->Advance(header_.block_length);
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }
        ++index_;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus EnterNestedGroup(
        NestedRepeatingGroupReader<Order>* child) noexcept {
        if (!active_) {
            return CodecStatus::kInvalidLength;
        }
        if (child == nullptr || child == this || child->active_) {
            return CodecStatus::kInvalidLength;
        }
        if (child_open_) {
            return CodecStatus::kInvalidLength;
        }
        if (index_ == 0) {
            return CodecStatus::kInvalidLength;
        }
        if (depth_ >= max_depth_) {
            return CodecStatus::kMaxDepthExceeded;
        }
        if (cursor_ == nullptr) {
            return CodecStatus::kInvalidLength;
        }

        // Validate and decode on a local first so a failed Begin leaves the
        // child's previous state untouched.
        NestedRepeatingGroupReader<Order> candidate{
            *cursor_, depth_, max_depth_, max_group_count_, acting_version_};
        const CodecStatus begin_status = candidate.Begin();
        if (begin_status != CodecStatus::kOk) {
            return begin_status;
        }

        child->cursor_ = candidate.cursor_;
        child->enclosing_depth_ = candidate.enclosing_depth_;
        child->max_depth_ = candidate.max_depth_;
        child->max_group_count_ = candidate.max_group_count_;
        child->acting_version_ = candidate.acting_version_;
        child->parent_ = this;
        child->depth_ = candidate.depth_;
        child->header_ = candidate.header_;
        child->index_ = candidate.index_;
        child->active_ = candidate.active_;
        child->child_open_ = false;
        child_open_ = true;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus Finish() noexcept {
        if (!active_) {
            return CodecStatus::kInvalidLength;
        }
        if (child_open_) {
            return CodecStatus::kInvalidLength;
        }
        if (index_ < header_.num_in_group) {
            return CodecStatus::kInvalidLength;
        }

        active_ = false;
        depth_ = 0;
        if (parent_ != nullptr) {
            parent_->child_open_ = false;
            parent_ = nullptr;
        }
        return CodecStatus::kOk;
    }

    [[nodiscard]] bool IsActive() const noexcept { return active_; }
    [[nodiscard]] std::size_t Depth() const noexcept { return depth_; }
    [[nodiscard]] std::uint16_t NumInGroup() const noexcept {
        return header_.num_in_group;
    }
    [[nodiscard]] std::uint16_t BlockLength() const noexcept {
        return header_.block_length;
    }
    [[nodiscard]] std::uint16_t Count() const noexcept { return index_; }

private:
    DecoderCursor<Order>* cursor_{nullptr};
    std::size_t enclosing_depth_{0};
    std::size_t max_depth_{kDefaultMaxGroupDepth};
    std::uint16_t max_group_count_{kDefaultMaxGroupCount};
    std::uint16_t acting_version_{0};
    std::size_t depth_{0};
    GroupHeader header_{};
    std::uint16_t index_{0};
    bool active_{false};
    bool child_open_{false};
    NestedRepeatingGroupReader* parent_{nullptr};
};

template <Endianness Order = Endianness::kLittle>
using RepeatingGroupReader = NestedRepeatingGroupReader<Order>;

template <Endianness Order = Endianness::kLittle>
class RepeatingGroupWriter {
public:
    RepeatingGroupWriter() noexcept = default;
    RepeatingGroupWriter(const RepeatingGroupWriter&) = delete;
    RepeatingGroupWriter& operator=(const RepeatingGroupWriter&) = delete;
    RepeatingGroupWriter(RepeatingGroupWriter&&) = delete;
    RepeatingGroupWriter& operator=(RepeatingGroupWriter&&) = delete;

    RepeatingGroupWriter(
        EncoderCursor<Order>& cursor,
        std::size_t enclosing_depth = 0,
        std::size_t max_depth = kDefaultMaxGroupDepth,
        std::uint16_t max_group_count = kDefaultMaxGroupCount) noexcept
        : cursor_(&cursor),
          enclosing_depth_(enclosing_depth),
          max_depth_(max_depth),
          max_group_count_(max_group_count) {}

    [[nodiscard]] CodecStatus BeginGroup(std::uint16_t block_length) noexcept {
        if (begun_ || finished_) {
            return CodecStatus::kInvalidLength;
        }
        if (cursor_ == nullptr || cursor_->IsInBlock()) {
            return CodecStatus::kInvalidLength;
        }
        if (enclosing_depth_ >= max_depth_) {
            return CodecStatus::kMaxDepthExceeded;
        }
        if (cursor_->Remaining() < GroupHeader::kEncodedBytes) {
            return CodecStatus::kOverflow;
        }

        std::span<std::byte> slot =
            cursor_->RemainingSpan().first(GroupHeader::kEncodedBytes);
        const GroupHeader header{block_length, 0};
        const CodecStatus encode_status =
            EncodeGroupHeader<Order>(header, slot);
        if (encode_status != CodecStatus::kOk) {
            return encode_status;
        }
        const std::size_t header_pos = cursor_->Position();
        const CodecStatus advance_status =
            cursor_->Advance(GroupHeader::kEncodedBytes);
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }

        header_ = header;
        header_span_ = slot;
        header_pos_ = header_pos;
        depth_ = enclosing_depth_ + 1;
        count_ = 0;
        child_open_ = false;
        begun_ = true;
        finished_ = false;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus Next(FixedBlockWriter<Order>* out) noexcept {
        if (!begun_ || finished_) {
            return CodecStatus::kInvalidLength;
        }
        if (child_open_) {
            return CodecStatus::kInvalidLength;
        }
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (count_ >= max_group_count_ ||
            count_ >= std::numeric_limits<std::uint16_t>::max()) {
            return CodecStatus::kGroupCountOverflow;
        }
        if (cursor_ == nullptr || cursor_->IsInBlock()) {
            return CodecStatus::kInvalidLength;
        }
        if (header_.block_length > cursor_->Remaining()) {
            return CodecStatus::kOverflow;
        }

        const std::size_t block_len = header_.block_length;
        *out = FixedBlockWriter<Order>{
            cursor_->RemainingSpan().first(block_len)};
        const CodecStatus advance_status = cursor_->Advance(block_len);
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }
        ++count_;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus BeginNestedGroup(
        RepeatingGroupWriter<Order>* child,
        std::uint16_t block_length) noexcept {
        if (!begun_ || finished_) {
            return CodecStatus::kInvalidLength;
        }
        if (child == nullptr || child == this) {
            return CodecStatus::kInvalidLength;
        }
        if (child->begun_ && !child->finished_) {
            return CodecStatus::kInvalidLength;
        }
        if (child_open_) {
            return CodecStatus::kInvalidLength;
        }
        if (count_ == 0) {
            return CodecStatus::kInvalidLength;
        }
        if (depth_ >= max_depth_) {
            return CodecStatus::kMaxDepthExceeded;
        }

        if (cursor_ == nullptr) {
            return CodecStatus::kInvalidLength;
        }

        // Validate and write the header on a local first so a failed Begin
        // leaves the child's previous state untouched.
        RepeatingGroupWriter<Order> candidate{
            *cursor_, depth_, max_depth_, max_group_count_};
        const CodecStatus begin_status = candidate.BeginGroup(block_length);
        if (begin_status != CodecStatus::kOk) {
            return begin_status;
        }

        child->cursor_ = candidate.cursor_;
        child->enclosing_depth_ = candidate.enclosing_depth_;
        child->max_depth_ = candidate.max_depth_;
        child->max_group_count_ = candidate.max_group_count_;
        child->parent_ = this;
        child->depth_ = candidate.depth_;
        child->header_ = candidate.header_;
        child->header_span_ = candidate.header_span_;
        child->header_pos_ = candidate.header_pos_;
        child->count_ = candidate.count_;
        child->child_open_ = false;
        child->begun_ = candidate.begun_;
        child->finished_ = candidate.finished_;
        child_open_ = true;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus Finish() noexcept {
        if (!begun_ || finished_) {
            return CodecStatus::kInvalidLength;
        }
        if (child_open_) {
            return CodecStatus::kInvalidLength;
        }

        header_.num_in_group = count_;
        const CodecStatus encode_status =
            EncodeGroupHeader<Order>(header_, header_span_);
        if (encode_status != CodecStatus::kOk) {
            return encode_status;
        }
        finished_ = true;
        if (parent_ != nullptr) {
            parent_->child_open_ = false;
            parent_ = nullptr;
        }
        return CodecStatus::kOk;
    }

    [[nodiscard]] bool IsActive() const noexcept {
        return begun_ && !finished_;
    }
    [[nodiscard]] bool IsFinished() const noexcept { return finished_; }
    [[nodiscard]] std::size_t Depth() const noexcept { return depth_; }
    [[nodiscard]] std::size_t HeaderPosition() const noexcept {
        return header_pos_;
    }
    [[nodiscard]] std::uint16_t BlockLength() const noexcept {
        return header_.block_length;
    }
    [[nodiscard]] std::uint16_t Count() const noexcept { return count_; }
    [[nodiscard]] std::uint16_t NumInGroup() const noexcept {
        return header_.num_in_group;
    }

private:
    EncoderCursor<Order>* cursor_{nullptr};
    std::size_t enclosing_depth_{0};
    std::size_t max_depth_{kDefaultMaxGroupDepth};
    std::uint16_t max_group_count_{kDefaultMaxGroupCount};
    std::size_t depth_{0};
    GroupHeader header_{};
    std::span<std::byte> header_span_{};
    std::size_t header_pos_{0};
    std::uint16_t count_{0};
    bool begun_{false};
    bool finished_{false};
    bool child_open_{false};
    RepeatingGroupWriter* parent_{nullptr};
};

}  // namespace te::sbe
