#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "event_bus/shm_layout.h"

namespace event_bus {

// 固定大小共享内存环形日志；文件生命周期与格式校验由本类管理。
class ShmJournal final {
 public:
  ~ShmJournal();

  ShmJournal(const ShmJournal&) = delete;
  ShmJournal& operator=(const ShmJournal&) = delete;
  ShmJournal(ShmJournal&&) = delete;
  ShmJournal& operator=(ShmJournal&&) = delete;

  // 创建一个新的共享内存对象；同名对象已存在时失败。
  [[nodiscard]] static std::unique_ptr<ShmJournal> Create(
      std::string_view name,
      ShmJournalLayout layout,
      std::string* error = nullptr);

  // 以读写方式打开已有对象，并恢复尚未写入控制头的提交序号。
  [[nodiscard]] static std::unique_ptr<ShmJournal> Open(
      std::string_view name,
      std::string* error = nullptr);

  // 以只读方式打开已有对象；不修改文件内容。
  [[nodiscard]] static std::unique_ptr<ShmJournal> OpenReadOnly(
      std::string_view name,
      std::string* error = nullptr);

  [[nodiscard]] static bool Unlink(
      std::string_view name,
      std::string* error = nullptr);

  [[nodiscard]] bool writable() const noexcept {
    return writable_;
  }

  [[nodiscard]] const ShmHeader& header() const noexcept {
    return *header_;
  }

  [[nodiscard]] const ShmJournalLayout& layout() const noexcept {
    return layout_;
  }

  [[nodiscard]] std::uint64_t write_seq() const noexcept {
    return header_->write_seq.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint64_t active_epoch() const noexcept {
    return header_->active_epoch.load(std::memory_order_acquire);
  }

  // 单写者入口；按固定槽位格式写入并返回本次全局序号。
  [[nodiscard]] std::optional<std::uint64_t> Append(
      std::span<const std::byte> payload) noexcept;

  // 扫描控制头之后连续的已提交槽位，并推进 write_seq。
  void RecoverWriteSequence() noexcept;

  // sequence 从 1 开始；返回值用于后续通道层做无锁读写。
  [[nodiscard]] std::atomic<std::uint64_t>& SlotCommitSequence(
      std::uint64_t sequence) noexcept;

  [[nodiscard]] const std::atomic<std::uint64_t>& SlotCommitSequence(
      std::uint64_t sequence) const noexcept;

  [[nodiscard]] std::span<std::byte> SlotPayload(
      std::uint64_t sequence) noexcept;

  [[nodiscard]] std::span<const std::byte> SlotPayload(
      std::uint64_t sequence) const noexcept;

 private:
  ShmJournal(int fd,
             void* mapping,
             ShmJournalLayout layout,
             bool writable) noexcept;

  int fd_{-1};
  void* mapping_{nullptr};
  ShmHeader* header_{nullptr};
  ShmJournalLayout layout_;
  bool writable_{false};
};

}  // namespace event_bus
