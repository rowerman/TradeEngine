#include "event_bus/shm_journal.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>

namespace event_bus {
namespace {

void SetError(std::string* error, const std::string& message) {
  if (error != nullptr) {
    *error = message;
  }
}

bool ValidateName(std::string_view name, std::string* error) {
  if (name.size() <= 1 || name.front() != '/' ||
      name.find('/', 1) != std::string_view::npos ||
      name.find('\0') != std::string_view::npos) {
    SetError(error, "共享内存名称必须以 '/' 开头且不能包含其他 '/'");
    return false;
  }
  return true;
}

std::string OpenError(std::string_view name, int error_number) {
  return "打开共享内存 " + std::string(name) + " 失败: " +
         std::strerror(error_number);
}

bool ReadFileSize(int fd, std::uint64_t* size, std::string* error) {
  struct stat status {};
  if (fstat(fd, &status) != 0) {
    SetError(error, "读取共享内存文件信息失败: " +
                        std::string(std::strerror(errno)));
    return false;
  }
  if (status.st_size < 0) {
    SetError(error, "共享内存文件大小无效");
    return false;
  }
  *size = static_cast<std::uint64_t>(status.st_size);
  return true;
}

bool ValidateHeader(const ShmHeader& header,
                    std::uint64_t file_size,
                    std::optional<ShmJournalLayout>* layout,
                    std::string* error) {
  if (header.magic.load(std::memory_order_acquire) !=
      kShmJournalMagic) {
    SetError(error, "共享内存魔数校验失败");
    return false;
  }
  if (header.version != kShmJournalVersion) {
    SetError(error, "共享内存版本不受支持: " +
                        std::to_string(header.version));
    return false;
  }

  const std::optional<ShmJournalLayout> parsed =
      ShmJournalLayout::Create(header.slot_size, header.capacity);
  if (!parsed.has_value()) {
    SetError(error, "共享内存槽位布局无效");
    return false;
  }
  if (parsed->total_size() != file_size) {
    SetError(error, "共享内存文件大小与控制头不一致");
    return false;
  }
  *layout = *parsed;
  return true;
}

void StorePayloadWords(std::byte* destination,
                       std::size_t destination_size,
                       std::span<const std::byte> payload) noexcept {
  // 按 64 位原子字写满负载区，较短负载的尾部同时清零。
  const std::size_t word_count = destination_size / sizeof(std::uint64_t);
  for (std::size_t word_index = 0; word_index < word_count; ++word_index) {
    const std::size_t offset = word_index * sizeof(std::uint64_t);
    std::uint64_t word = 0;
    if (offset < payload.size()) {
      const std::size_t remaining = payload.size() - offset;
      const std::size_t copy_size =
          remaining < sizeof(word) ? remaining : sizeof(word);
      std::memcpy(&word, payload.data() + offset, copy_size);
    }
    std::atomic_ref<std::uint64_t>(
        *reinterpret_cast<std::uint64_t*>(destination + offset))
        .store(word, std::memory_order_relaxed);
  }
}

}  // namespace

ShmJournal::ShmJournal(int fd,
                       void* mapping,
                       ShmJournalLayout layout,
                       bool writable) noexcept
    : fd_(fd),
      mapping_(mapping),
      header_(static_cast<ShmHeader*>(mapping)),
      layout_(layout),
      writable_(writable) {}

ShmJournal::~ShmJournal() {
  if (mapping_ != nullptr) {
    munmap(mapping_, static_cast<std::size_t>(layout_.total_size()));
  }
  if (fd_ >= 0) {
    close(fd_);
  }
}

std::unique_ptr<ShmJournal> ShmJournal::Create(
    std::string_view name,
    ShmJournalLayout layout,
    std::string* error) {
  if (!ValidateName(name, error)) {
    return nullptr;
  }
  if (layout.total_size() >
      static_cast<std::uint64_t>(
          std::numeric_limits<off_t>::max())) {
    SetError(error, "共享内存文件大小超出当前平台限制");
    return nullptr;
  }

  const std::string object_name(name);
  const int fd = shm_open(object_name.c_str(),
                          O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
                          0600);
  if (fd < 0) {
    SetError(error, "创建共享内存 " + object_name + " 失败: " +
                        std::strerror(errno));
    return nullptr;
  }

  if (ftruncate(fd, static_cast<off_t>(layout.total_size())) != 0) {
    SetError(error, "调整共享内存大小失败: " +
                        std::string(std::strerror(errno)));
    close(fd);
    shm_unlink(object_name.c_str());
    return nullptr;
  }

  void* const mapping =
      mmap(nullptr, static_cast<std::size_t>(layout.total_size()),
           PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mapping == MAP_FAILED) {
    SetError(error, "映射共享内存失败: " +
                        std::string(std::strerror(errno)));
    close(fd);
    shm_unlink(object_name.c_str());
    return nullptr;
  }

  auto journal = std::unique_ptr<ShmJournal>(
      new (std::nothrow)
          ShmJournal(fd, mapping, layout, true));
  if (!journal) {
    SetError(error, "分配共享内存日志对象失败");
    munmap(mapping, static_cast<std::size_t>(layout.total_size()));
    close(fd);
    shm_unlink(object_name.c_str());
    return nullptr;
  }

  auto* const header = static_cast<ShmHeader*>(mapping);
  new (header) ShmHeader{};
  header->version = kShmJournalVersion;
  header->slot_size = layout.slot_size();
  header->capacity = layout.capacity();
  for (std::uint64_t index = 0; index < layout.capacity(); ++index) {
    auto* const slot =
        reinterpret_cast<std::atomic<std::uint64_t>*>(
            static_cast<std::byte*>(mapping) +
            kShmHeaderBytes + index * layout.slot_size());
    new (slot) std::atomic<std::uint64_t>{0};
  }
  // 全部元数据和槽位初始化完成后再发布魔数。
  header->magic.store(kShmJournalMagic, std::memory_order_release);
  return journal;
}

std::unique_ptr<ShmJournal> ShmJournal::Open(
    std::string_view name,
    std::string* error) {
  if (!ValidateName(name, error)) {
    return nullptr;
  }

  const std::string object_name(name);
  const int fd = shm_open(object_name.c_str(), O_RDWR | O_CLOEXEC, 0);
  if (fd < 0) {
    SetError(error, OpenError(name, errno));
    return nullptr;
  }

  std::uint64_t file_size = 0;
  if (!ReadFileSize(fd, &file_size, error)) {
    close(fd);
    return nullptr;
  }
  if (file_size < kShmHeaderBytes ||
      file_size >
          static_cast<std::uint64_t>(
              std::numeric_limits<std::size_t>::max())) {
    SetError(error, "共享内存文件大小无效");
    close(fd);
    return nullptr;
  }

  void* const mapping =
      mmap(nullptr, static_cast<std::size_t>(file_size),
           PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mapping == MAP_FAILED) {
    SetError(error, "映射共享内存失败: " +
                        std::string(std::strerror(errno)));
    close(fd);
    return nullptr;
  }

  std::optional<ShmJournalLayout> layout;
  if (!ValidateHeader(*static_cast<const ShmHeader*>(mapping),
                      file_size, &layout, error)) {
    munmap(mapping, static_cast<std::size_t>(file_size));
    close(fd);
    return nullptr;
  }

  auto journal = std::unique_ptr<ShmJournal>(
      new (std::nothrow)
          ShmJournal(fd, mapping, *layout, true));
  if (!journal) {
    SetError(error, "分配共享内存日志对象失败");
    munmap(mapping, static_cast<std::size_t>(file_size));
    close(fd);
    return nullptr;
  }
  journal->RecoverWriteSequence();
  return journal;
}

std::unique_ptr<ShmJournal> ShmJournal::OpenReadOnly(
    std::string_view name,
    std::string* error) {
  if (!ValidateName(name, error)) {
    return nullptr;
  }

  const std::string object_name(name);
  const int fd = shm_open(object_name.c_str(), O_RDONLY | O_CLOEXEC, 0);
  if (fd < 0) {
    SetError(error, OpenError(name, errno));
    return nullptr;
  }

  std::uint64_t file_size = 0;
  if (!ReadFileSize(fd, &file_size, error)) {
    close(fd);
    return nullptr;
  }
  if (file_size < kShmHeaderBytes ||
      file_size >
          static_cast<std::uint64_t>(
              std::numeric_limits<std::size_t>::max())) {
    SetError(error, "共享内存文件大小无效");
    close(fd);
    return nullptr;
  }

  void* const mapping =
      mmap(nullptr, static_cast<std::size_t>(file_size),
           PROT_READ, MAP_SHARED, fd, 0);
  if (mapping == MAP_FAILED) {
    SetError(error, "映射共享内存失败: " +
                        std::string(std::strerror(errno)));
    close(fd);
    return nullptr;
  }

  std::optional<ShmJournalLayout> layout;
  if (!ValidateHeader(*static_cast<const ShmHeader*>(mapping),
                      file_size, &layout, error)) {
    munmap(mapping, static_cast<std::size_t>(file_size));
    close(fd);
    return nullptr;
  }

  auto journal = std::unique_ptr<ShmJournal>(
      new (std::nothrow) ShmJournal(fd, mapping, *layout, false));
  if (!journal) {
    SetError(error, "分配共享内存日志对象失败");
    munmap(mapping, static_cast<std::size_t>(file_size));
    close(fd);
    return nullptr;
  }
  return journal;
}

bool ShmJournal::Unlink(std::string_view name,
                        std::string* error) {
  if (!ValidateName(name, error)) {
    return false;
  }
  const std::string object_name(name);
  if (shm_unlink(object_name.c_str()) != 0) {
    SetError(error, "删除共享内存 " + object_name + " 失败: " +
                        std::strerror(errno));
    return false;
  }
  return true;
}

std::optional<std::uint64_t> ShmJournal::Append(
    std::span<const std::byte> payload) noexcept {
  if (!writable_ ||
      payload.size() >
          static_cast<std::size_t>(layout_.payload_capacity())) {
    return std::nullopt;
  }

  const std::uint64_t current =
      header_->write_seq.load(std::memory_order_acquire);
  if (current == std::numeric_limits<std::uint64_t>::max()) {
    return std::nullopt;
  }
  const std::uint64_t sequence = current + 1;

  // 先使旧槽位失效，完整提交负载后再发布槽位和控制头序号。
  std::atomic<std::uint64_t>& commit =
      SlotCommitSequence(sequence);
  commit.store(0, std::memory_order_seq_cst);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  const std::span<std::byte> destination =
      SlotPayload(sequence);
  StorePayloadWords(destination.data(), destination.size(), payload);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  commit.store(sequence, std::memory_order_release);
  header_->write_seq.store(sequence, std::memory_order_release);
  return sequence;
}

void ShmJournal::RecoverWriteSequence() noexcept {
  if (!writable_) {
    return;
  }

  std::uint64_t sequence =
      header_->write_seq.load(std::memory_order_acquire);
  // 只恢复控制头之后连续匹配的提交，遇到断点立即停止。
  for (std::uint64_t count = 0; count < layout_.capacity(); ++count) {
    if (sequence == std::numeric_limits<std::uint64_t>::max()) {
      break;
    }
    const std::uint64_t expected = sequence + 1;
    if (SlotCommitSequence(expected).load(std::memory_order_acquire) !=
        expected) {
      break;
    }
    sequence = expected;
  }
  header_->write_seq.store(sequence, std::memory_order_release);
}

std::atomic<std::uint64_t>& ShmJournal::SlotCommitSequence(
    std::uint64_t sequence) noexcept {
  return const_cast<std::atomic<std::uint64_t>&>(
      static_cast<const ShmJournal*>(this)->SlotCommitSequence(sequence));
}

const std::atomic<std::uint64_t>& ShmJournal::SlotCommitSequence(
    std::uint64_t sequence) const noexcept {
  const auto* const address =
      reinterpret_cast<const std::atomic<std::uint64_t>*>(
          static_cast<const std::byte*>(mapping_) +
          layout_.SlotOffset(sequence));
  return *address;
}

std::span<std::byte> ShmJournal::SlotPayload(
    std::uint64_t sequence) noexcept {
  auto* const address =
      static_cast<std::byte*>(mapping_) +
      layout_.SlotOffset(sequence) + kShmCommitBytes;
  return {address,
          static_cast<std::size_t>(layout_.payload_capacity())};
}

std::span<const std::byte> ShmJournal::SlotPayload(
    std::uint64_t sequence) const noexcept {
  const auto* const address =
      static_cast<const std::byte*>(mapping_) +
      layout_.SlotOffset(sequence) + kShmCommitBytes;
  return {address,
          static_cast<std::size_t>(layout_.payload_capacity())};
}

}  // namespace event_bus
