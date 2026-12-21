#include "gateway/market/md_gateway.h"
#include "gateway/order/drop_copy_tap.h"
#include "gateway/order/order_gateway.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "event_bus/shm_channel.h"
#include "event_bus/shm_journal.h"
#include "matchcore/engine/egress_router.h"
#include "matchcore/engine/matching_shard.h"
#include "matchcore/engine/sequencer.h"

namespace {

using namespace std::chrono_literals;
namespace market = gateway::market;
namespace order = gateway::order;
namespace wire = gateway::wire;

constexpr trading::SymbolId kSymbolId = 7;
constexpr trading::AccountId kBuyerAccount = 42;
constexpr trading::AccountId kSellerAccount = 43;
constexpr trading::AccountId kBotAccount = 44;
constexpr order::SessionId kBuyerSession = 7;
constexpr order::SessionId kSellerSession = 8;
constexpr order::SessionId kBotSession = 9;
constexpr std::int64_t kPrice = 10'000;
constexpr std::string_view kMulticastGroup = "239.255.43.7";
constexpr std::string_view kMulticastInterface = "127.0.0.1";

enum class AuditKind : std::uint8_t {
  kAck = 1,
  kTrade = 2,
  kCanceled = 3,
  kRejected = 4,
};

struct AuditRecord {
  std::uint64_t copy_sequence{0};
  AuditKind kind{AuditKind::kAck};
  std::uint64_t order_id{0};
  std::uint64_t trade_id{0};
  std::uint64_t maker_order_id{0};
  std::uint64_t taker_order_id{0};
  std::uint64_t maker_account_id{0};
  std::uint64_t taker_account_id{0};
  std::int64_t price{0};
  std::int64_t qty{0};
};

void WriteAll(int fd, std::span<const std::byte> bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t written =
        ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (written > 0) {
      offset += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    return;
  }
}

void WriteText(int fd, std::string_view text) {
  WriteAll(
      fd, std::span<const std::byte>(
              reinterpret_cast<const std::byte*>(text.data()),
              text.size()));
}

int SetNonBlocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  return flags < 0 ? -1 : ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

class ChildProcess final {
 public:
  ChildProcess() = default;
  ChildProcess(pid_t pid, int control_fd, int output_fd)
      : pid_(pid), control_fd_(control_fd), output_fd_(output_fd) {}

  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;

  ChildProcess(ChildProcess&& other) noexcept
      : pid_(std::exchange(other.pid_, -1)),
        control_fd_(std::exchange(other.control_fd_, -1)),
        output_fd_(std::exchange(other.output_fd_, -1)),
        pending_(std::move(other.pending_)),
        output_eof_(std::exchange(other.output_eof_, true)) {}

  ChildProcess& operator=(ChildProcess&& other) noexcept {
    if (this != &other) {
      Terminate();
      pid_ = std::exchange(other.pid_, -1);
      control_fd_ = std::exchange(other.control_fd_, -1);
      output_fd_ = std::exchange(other.output_fd_, -1);
      pending_ = std::move(other.pending_);
      output_eof_ = std::exchange(other.output_eof_, true);
    }
    return *this;
  }

  ~ChildProcess() {
    Terminate();
  }

  [[nodiscard]] bool valid() const noexcept {
    return pid_ > 0;
  }

  [[nodiscard]] bool ReadLine(std::string* line,
                              std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      const auto newline = std::find(
          pending_.begin(), pending_.end(), static_cast<std::byte>('\n'));
      if (newline != pending_.end()) {
        line->assign(
            reinterpret_cast<const char*>(pending_.data()),
            static_cast<std::size_t>(
                newline - pending_.begin()));
        pending_.erase(pending_.begin(), newline + 1);
        return true;
      }
      if (output_eof_) {
        return false;
      }
      if (!ReadAvailable(deadline)) {
        return false;
      }
    }
  }

  template <typename Value>
  [[nodiscard]] bool ReadExact(
      Value* value, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (pending_.size() < sizeof(Value)) {
      if (output_eof_ || !ReadAvailable(deadline)) {
        return false;
      }
    }
    std::memcpy(value, pending_.data(), sizeof(Value));
    pending_.erase(
        pending_.begin(),
        pending_.begin() + static_cast<std::ptrdiff_t>(sizeof(Value)));
    return true;
  }

  [[nodiscard]] bool CollectUntilExit(
      std::chrono::milliseconds timeout, std::string* output,
      int* exit_status) {
    output->assign(
        reinterpret_cast<const char*>(pending_.data()),
        pending_.size());
    pending_.clear();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      DrainOutput(output);
      int status = 0;
      const pid_t waited = ::waitpid(pid_, &status, WNOHANG);
      if (waited == pid_) {
        pid_ = -1;
        DrainOutput(output);
        CloseOutput();
        *exit_status = status;
        return true;
      }
      if (waited < 0 && errno != EINTR) {
        return false;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      pollfd descriptor{
          .fd = output_fd_,
          .events = POLLIN,
          .revents = 0,
      };
      static_cast<void>(
          ::poll(&descriptor, 1, 20));
    }
  }

  [[nodiscard]] bool SendStop() noexcept {
    if (pid_ <= 0 || control_fd_ < 0) {
      return false;
    }
    const std::byte command{1};
    const ssize_t written =
        ::write(control_fd_, &command, sizeof(command));
    return written == sizeof(command);
  }

  [[nodiscard]] bool WaitForExit(
      std::chrono::milliseconds timeout) {
    if (pid_ <= 0) {
      return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      int status = 0;
      const pid_t waited = ::waitpid(pid_, &status, WNOHANG);
      if (waited == pid_) {
        pid_ = -1;
        CloseControl();
        CloseOutput();
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
      }
      if (waited < 0 && errno != EINTR) {
        return false;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

 private:
  [[nodiscard]] bool ReadAvailable(
      std::chrono::steady_clock::time_point deadline) {
    if (output_fd_ < 0) {
      return false;
    }
    while (true) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now())
              .count();
      if (remaining <= 0) {
        static_cast<void>(DrainAvailable());
        return false;
      }
      pollfd descriptor{
          .fd = output_fd_,
          .events = POLLIN | POLLHUP,
          .revents = 0,
      };
      const int ready =
          ::poll(&descriptor, 1, static_cast<int>(remaining));
      if (ready < 0 && errno == EINTR) {
        continue;
      }
      if (ready <= 0) {
        return false;
      }
      if (!DrainAvailable()) {
        output_eof_ = true;
        return false;
      }
      return !pending_.empty();
    }
  }

  [[nodiscard]] bool DrainAvailable() {
    std::array<std::byte, 4096> buffer{};
    while (true) {
      const ssize_t received =
          ::read(output_fd_, buffer.data(), buffer.size());
      if (received > 0) {
        pending_.insert(
            pending_.end(), buffer.begin(),
            buffer.begin() + received);
        continue;
      }
      if (received == 0) {
        output_eof_ = true;
        return false;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return true;
      }
      output_eof_ = true;
      return false;
    }
  }

  void DrainOutput(std::string* output) {
    if (output_fd_ >= 0 &&
        pending_.empty() &&
        DrainAvailable()) {
      output->append(
          reinterpret_cast<const char*>(pending_.data()),
          pending_.size());
      pending_.clear();
    } else if (!pending_.empty()) {
      output->append(
          reinterpret_cast<const char*>(pending_.data()),
          pending_.size());
      pending_.clear();
    }
  }

  void CloseControl() {
    if (control_fd_ >= 0) {
      ::close(control_fd_);
      control_fd_ = -1;
    }
  }

  void CloseOutput() {
    if (output_fd_ >= 0) {
      ::close(output_fd_);
      output_fd_ = -1;
    }
  }

  void Terminate() noexcept {
    if (pid_ <= 0) {
      CloseControl();
      CloseOutput();
      return;
    }
    if (control_fd_ >= 0) {
      static_cast<void>(SendStop());
      static_cast<void>(WaitForExit(2s));
      // WaitForExit 可能因非零退出码返回 false，但已回收子进程并将 pid_ 置为 -1。
      if (pid_ <= 0) {
        CloseControl();
        CloseOutput();
        return;
      }
    } else if (pid_ > 0) {
      static_cast<void>(::kill(pid_, SIGTERM));
      static_cast<void>(WaitForExit(1s));
      // 被 SIGTERM 终止的子进程会返回 false，必须再次检查 pid_，避免 kill(-1, SIGKILL)。
      if (pid_ <= 0) {
        CloseControl();
        CloseOutput();
        return;
      }
    }
    if (pid_ > 0) {
      static_cast<void>(::kill(pid_, SIGKILL));
      int status = 0;
      static_cast<void>(::waitpid(pid_, &status, 0));
      pid_ = -1;
    }
    CloseControl();
    CloseOutput();
  }

  pid_t pid_{-1};
  int control_fd_{-1};
  int output_fd_{-1};
  std::vector<std::byte> pending_;
  bool output_eof_{false};
};

using WorkerEntry = std::function<int(int control_fd, int output_fd)>;

ChildProcess SpawnWorker(const WorkerEntry& entry) {
  int control[2]{-1, -1};
  int output[2]{-1, -1};
  if (::pipe2(control, O_CLOEXEC) != 0 ||
      ::pipe2(output, O_CLOEXEC) != 0) {
    return {};
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    return {};
  }
  if (pid == 0) {
    ::close(control[1]);
    ::close(output[0]);
    ::signal(SIGPIPE, SIG_IGN);
    const int status = entry(control[0], output[1]);
    ::close(control[0]);
    ::close(output[1]);
    ::_exit(status);
  }
  ::close(control[0]);
  ::close(output[1]);
  static_cast<void>(SetNonBlocking(output[0]));
  return ChildProcess(pid, control[1], output[0]);
}

ChildProcess SpawnPython(std::vector<std::string> arguments) {
  int output[2]{-1, -1};
  if (::pipe2(output, O_CLOEXEC) != 0) {
    return {};
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    return {};
  }
  if (pid == 0) {
    ::close(output[0]);
    static_cast<void>(::dup2(output[1], STDOUT_FILENO));
    static_cast<void>(::dup2(output[1], STDERR_FILENO));
    if (output[1] != STDOUT_FILENO &&
        output[1] != STDERR_FILENO) {
      ::close(output[1]);
    }
    static_cast<void>(
        ::setenv("PYTHONDONTWRITEBYTECODE", "1", 1));
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (std::string& argument : arguments) {
      argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    ::execv(argv.front(), argv.data());
    ::_exit(127);
  }
  ::close(output[1]);
  static_cast<void>(SetNonBlocking(output[0]));
  return ChildProcess(pid, -1, output[0]);
}

bool StopRequested(int control_fd, int timeout_ms) {
  pollfd descriptor{
      .fd = control_fd,
      .events = POLLIN | POLLHUP,
      .revents = 0,
  };
  const int ready = ::poll(&descriptor, 1, timeout_ms);
  if (ready <= 0) {
    return false;
  }
  std::byte command{0};
  const ssize_t received =
      ::read(control_fd, &command, sizeof(command));
  return received >= 0;
}

struct ShmFile {
  explicit ShmFile(std::string journal_name,
                   std::size_t slot_size,
                   std::size_t capacity)
      : name(std::move(journal_name)) {
    const auto layout = event_bus::ShmJournalLayout::Create(
        slot_size, capacity);
    if (layout.has_value()) {
      journal = event_bus::ShmJournal::Create(name, *layout);
    }
  }

  ~ShmFile() {
    if (journal != nullptr) {
      static_cast<void>(event_bus::ShmJournal::Unlink(name));
    }
  }

  ShmFile(const ShmFile&) = delete;
  ShmFile& operator=(const ShmFile&) = delete;

  [[nodiscard]] bool valid() const noexcept {
    return journal != nullptr;
  }

  std::string name;
  std::unique_ptr<event_bus::ShmJournal> journal;
};

class FixedTradeIdAllocator final
    : public matchcore::TradeIdRangeAllocator {
 public:
  bool Acquire(std::size_t min_count,
               matchcore::TradeIdRange& output) override {
    if (min_count == 0) {
      return false;
    }
    output.first = next_;
    output.last =
        next_ + static_cast<std::uint64_t>(min_count - 1);
    next_ = output.last + 1;
    return true;
  }

 private:
  trading::TradeId next_{1};
};

class ShmFeedSink final : public matchcore::MarketFeedSink {
 public:
  explicit ShmFeedSink(
      event_bus::ShmPublisher<trading::MarketFeedFrame>& publisher)
      : publisher_(publisher) {}

  void PublishMarketFeed(
      const trading::MarketFeedFrame& frame) override {
    if (!publisher_.TryPush(frame)) {
      throw std::runtime_error("md_out 写入失败");
    }
  }

 private:
  event_bus::ShmPublisher<trading::MarketFeedFrame>& publisher_;
};

class ShmEventSink final : public matchcore::MatchEventSink {
 public:
  explicit ShmEventSink(
      event_bus::ShmPublisher<trading::MatchEvent>& publisher)
      : publisher_(publisher) {}

  void PublishMatchEvent(
      const trading::MatchEvent& event) override {
    if (!publisher_.TryPush(event)) {
      throw std::runtime_error("rpt_out 写入失败");
    }
  }

 private:
  event_bus::ShmPublisher<trading::MatchEvent>& publisher_;
};

class NullEventSink final : public matchcore::MatchEventSink {
 public:
  void PublishMatchEvent(const trading::MatchEvent&) override {}
};

int RunCore(const std::string& order_name,
            const std::string& feed_name,
            const std::string& report_name,
            int control_fd, int output_fd) {
  try {
    auto input =
        event_bus::ShmJournal::OpenReadOnly(order_name);
    auto feed = event_bus::ShmJournal::Open(feed_name);
    auto reports = event_bus::ShmJournal::Open(report_name);
    if (input == nullptr || feed == nullptr ||
        reports == nullptr) {
      throw std::runtime_error("核心无法打开 SHM 日志");
    }

    event_bus::ShmSubscriber<trading::OrderCommand>
        subscriber(*input);
    event_bus::ShmPublisher<trading::MarketFeedFrame>
        feed_publisher(*feed);
    event_bus::ShmPublisher<trading::MatchEvent>
        report_publisher(*reports);
    ShmFeedSink feed_sink(feed_publisher);
    ShmEventSink event_sink(report_publisher);
    NullEventSink null_sink;
    FixedTradeIdAllocator trade_ids;

    using Sequencer =
        matchcore::Sequencer<1, 256, 256, 64>;
    using Shard =
        matchcore::MatchingShard<
            256, 256, matchcore::kEgressQueueCapacity>;
    Sequencer sequencer;
    Shard shard(sequencer.ShardQueue(0));
    shard.RegisterSymbol(kSymbolId);
    std::array<matchcore::EgressQueue*, 1> queues{
        &shard.output_queue(),
    };
    matchcore::EgressRouter egress(
        queues, trade_ids, feed_sink, null_sink,
        event_sink, 1, 16);

    trading::OrderId next_order_id = 1;
    WriteText(output_fd, "READY core\n");

    while (!StopRequested(control_fd, 10)) {
      bool progress = false;
      trading::OrderCommand command;
      while (subscriber.TryPop(command)) {
        if (command.cmd_type ==
                trading::CmdType::kNewOrder &&
            command.order_id == 0) {
          command.order_id = next_order_id++;
        }
        if (!sequencer.Submit(command)) {
          throw std::runtime_error("定序入口已满");
        }
      }
      progress =
          sequencer.DispatchBatch(64) > 0 || progress;
      progress =
          shard.ProcessAvailable(64) > 0 || progress;
      progress =
          egress.DrainAvailable(64) > 0 || progress;
      if (!progress) {
        std::this_thread::sleep_for(100us);
      }
    }
    return 0;
  } catch (const std::exception& error) {
    WriteText(
        output_fd,
        std::string("ERROR ") + error.what() + "\n");
    return 1;
  }
}

bool CredentialEquals(
    const std::array<char, wire::kCredentialBytes>& field,
    std::string_view expected) {
  if (expected.size() > field.size()) {
    return false;
  }
  for (std::size_t index = 0; index < field.size(); ++index) {
    const char wanted =
        index < expected.size() ? expected[index] : '\0';
    if (field[index] != wanted) {
      return false;
    }
  }
  return true;
}

std::optional<trading::AccountId> Authenticate(
    order::SessionId session_id,
    const wire::LogonMessage& logon) {
  if (!CredentialEquals(logon.username, "trader") ||
      !CredentialEquals(logon.password, "secret")) {
    return std::nullopt;
  }
  if (session_id == kBuyerSession) {
    return kBuyerAccount;
  }
  if (session_id == kSellerSession) {
    return kSellerAccount;
  }
  if (session_id == kBotSession) {
    return kBotAccount;
  }
  return std::nullopt;
}

order::SessionId SessionForAccount(
    trading::AccountId account_id) {
  if (account_id == kBuyerAccount) {
    return kBuyerSession;
  }
  if (account_id == kSellerAccount) {
    return kSellerSession;
  }
  return kBotSession;
}

class ReportBridge final {
 public:
  explicit ReportBridge(order::OrderEntryGateway& gateway)
      : gateway_(gateway) {}

  void Publish(const trading::MatchEvent& event) {
    if (const auto* ack =
            std::get_if<trading::OrderAckEvent>(&event)) {
      PublishAck(*ack);
      return;
    }
    if (const auto* trade =
            std::get_if<trading::TradeEvent>(&event)) {
      PublishFill(
          trade->maker_order_id, trade->maker_account_id,
          trade->maker_leaves_qty, *trade);
      PublishFill(
          trade->taker_order_id, trade->taker_account_id,
          trade->taker_leaves_qty, *trade);
      return;
    }
    if (const auto* canceled =
            std::get_if<trading::OrderCanceledEvent>(&event)) {
      PublishCanceled(*canceled);
      return;
    }
    if (const auto* rejected =
            std::get_if<trading::OrderRejectedEvent>(&event)) {
      static_cast<void>(gateway_.PublishReport(
          SessionForAccount(rejected->account_id),
          wire::RejectMessage{
              .request_id = rejected->req_id,
              .order_id = rejected->order_id,
              .timestamp_ns = rejected->timestamp_ns,
              .price = rejected->price,
              .qty = rejected->qty,
              .symbol_id = rejected->symbol_id,
              .side = rejected->side,
              .cmd_type = rejected->cmd_type,
              .reason = rejected->reason,
          }));
    }
  }

 private:
  struct OrderState {
    order::SessionId session_id{0};
    std::uint64_t request_id{0};
    trading::SymbolId symbol_id{0};
    trading::Side side{trading::Side::kBuy};
    trading::OrderType order_type{trading::OrderType::kLimit};
    trading::Price price{0};
    trading::Qty qty{0};
  };

  void PublishAck(const trading::OrderAckEvent& event) {
    const OrderState state{
        .session_id = SessionForAccount(event.account_id),
        .request_id = event.req_id,
        .symbol_id = event.symbol_id,
        .side = event.side,
        .order_type = event.order_type,
        .price = event.price,
        .qty = event.qty,
    };
    orders_[event.order_id] = state;
    static_cast<void>(gateway_.PublishReport(
        state.session_id,
        wire::ExecReportMessage{
            .order_id = event.order_id,
            .request_id = event.req_id,
            .trade_id = 0,
            .timestamp_ns = event.timestamp_ns,
            .account_id = event.account_id,
            .price = event.price,
            .qty = event.qty,
            .exec_price = 0,
            .exec_qty = 0,
            .leaves_qty = event.qty,
            .symbol_id = event.symbol_id,
            .side = event.side,
            .order_type = event.order_type,
            .exec_type = wire::ExecType::kAck,
        }));
  }

  void PublishFill(trading::OrderId order_id,
                   trading::AccountId account_id,
                   trading::Qty leaves_qty,
                   const trading::TradeEvent& trade) {
    const auto found = orders_.find(order_id);
    if (found == orders_.end()) {
      throw std::runtime_error("成交前缺少订单 Ack 状态");
    }
    const OrderState& state = found->second;
    static_cast<void>(gateway_.PublishReport(
        state.session_id,
        wire::ExecReportMessage{
            .order_id = order_id,
            .request_id = state.request_id,
            .trade_id = trade.trade_id,
            .timestamp_ns = trade.timestamp_ns,
            .account_id = account_id,
            .price = state.price,
            .qty = state.qty,
            .exec_price = trade.exec_price,
            .exec_qty = trade.exec_qty,
            .leaves_qty = leaves_qty,
            .symbol_id = state.symbol_id,
            .side = state.side,
            .order_type = state.order_type,
            .exec_type = wire::ExecType::kFill,
        }));
  }

  void PublishCanceled(
      const trading::OrderCanceledEvent& event) {
    const auto found = orders_.find(event.order_id);
    if (found == orders_.end()) {
      return;
    }
    const OrderState& state = found->second;
    static_cast<void>(gateway_.PublishReport(
        state.session_id,
        wire::ExecReportMessage{
            .order_id = event.order_id,
            .request_id = event.req_id,
            .trade_id = 0,
            .timestamp_ns = event.timestamp_ns,
            .account_id = event.account_id,
            .price = state.price,
            .qty = state.qty,
            .exec_price = 0,
            .exec_qty = event.canceled_qty,
            .leaves_qty = 0,
            .symbol_id = event.symbol_id,
            .side = event.side,
            .order_type = state.order_type,
            .exec_type = wire::ExecType::kCanceled,
        }));
  }

  order::OrderEntryGateway& gateway_;
  std::unordered_map<trading::OrderId, OrderState> orders_;
};

int RunGateway(const std::string& order_name,
               const std::string& feed_name,
               const std::string& report_name,
               int control_fd, int output_fd) {
  try {
    auto order_journal =
        event_bus::ShmJournal::Open(order_name);
    auto feed_journal =
        event_bus::ShmJournal::OpenReadOnly(feed_name);
    auto report_journal =
        event_bus::ShmJournal::OpenReadOnly(report_name);
    if (order_journal == nullptr || feed_journal == nullptr ||
        report_journal == nullptr) {
      throw std::runtime_error("网关无法打开 SHM 日志");
    }
    event_bus::ShmPublisher<trading::OrderCommand>
        order_publisher(*order_journal);
    event_bus::ShmSubscriber<trading::MarketFeedFrame>
        feed_subscriber(*feed_journal);
    event_bus::ShmSubscriber<trading::MatchEvent>
        report_subscriber(*report_journal);

    order::OrderEntryGateway order_gateway(
        order::OrderEntryGatewayConfig{
            .bind_address = "127.0.0.1",
            .port = 0,
            .max_connections = 64,
            .max_sessions = 64,
            .max_input_buffer_bytes = 64 * 1024,
            .max_output_buffer_bytes = 1024 * 1024,
            .max_pending_reports = 4096,
            .session =
                order::SessionConfig{
                    .heartbeat_timeout_ns = 30'000'000'000ULL,
                    .output_cache_capacity = 4096,
                    .rate_limit =
                        order::TokenBucketConfig{
                            .burst_tokens = 1000,
                            .refill_tokens_per_second = 1000,
                        },
                },
        },
        Authenticate,
        [&order_publisher](
            const trading::OrderCommand& command) {
          return order_publisher.TryPush(command);
        });
    market::MarketDataGateway market_gateway(
        market::MarketDataGatewayConfig{
            .multicast_address = std::string(kMulticastGroup),
            .multicast_port = 0,
            .multicast_interface =
                std::string(kMulticastInterface),
            .multicast_ttl = 1,
            .tcp_bind_address = "127.0.0.1",
            .tcp_port = 0,
            .history_capacity = 256,
            .max_connections = 64,
            .max_output_buffer_bytes = 64 * 1024,
            .poll_interval_ms = 1,
            .source_batch_size = 64,
        },
        [&feed_subscriber](
            trading::MarketFeedFrame& frame) {
          const event_bus::ReadStatus status =
              feed_subscriber.TryRead(frame);
          if (status == event_bus::ReadStatus::kOk) {
            return market::MarketFrameSourceStatus::kFrame;
          }
          if (status == event_bus::ReadStatus::kEmpty) {
            return market::MarketFrameSourceStatus::kEmpty;
          }
          return market::MarketFrameSourceStatus::kOverrun;
        });
    std::string error;
    if (!order_gateway.Start(&error) ||
        !market_gateway.Start(&error)) {
      throw std::runtime_error(
          "网关启动失败: " + error);
    }

    std::atomic<bool> running{true};
    ReportBridge report_bridge(order_gateway);
    std::thread order_thread(
        [&] { order_gateway.Run(); });
    std::thread market_thread(
        [&] { market_gateway.Run(); });
    std::thread report_thread([&] {
      while (running.load(std::memory_order_acquire)) {
        trading::MatchEvent event;
        const event_bus::ReadStatus status =
            report_subscriber.TryRead(event);
        if (status == event_bus::ReadStatus::kOk) {
          report_bridge.Publish(event);
          continue;
        }
        std::this_thread::sleep_for(100us);
      }
    });

    WriteText(
        output_fd,
        "READY " + std::to_string(order_gateway.local_port()) +
            " " + std::to_string(market_gateway.multicast_port()) +
            " " + std::to_string(market_gateway.tcp_port()) +
            "\n");
    while (!StopRequested(control_fd, 50)) {
    }
    order_gateway.Stop();
    market_gateway.Stop();
    running.store(false, std::memory_order_release);
    order_thread.join();
    market_thread.join();
    report_thread.join();
    return 0;
  } catch (const std::exception& error) {
    WriteText(
        output_fd,
        std::string("ERROR ") + error.what() + "\n");
    return 1;
  }
}

int RunDropCopy(const std::string& report_name,
                int control_fd, int output_fd) {
  try {
    auto report_journal =
        event_bus::ShmJournal::OpenReadOnly(report_name);
    if (report_journal == nullptr) {
      throw std::runtime_error("Drop Copy 无法打开回报日志");
    }
    event_bus::ShmSubscriber<trading::MatchEvent>
        subscriber(*report_journal);
    order::DropCopyTap tap(
        subscriber,
        [output_fd](const order::DropCopyRecord& record) {
          AuditRecord audit{
              .copy_sequence = record.sequence,
          };
          if (const auto* ack =
                  std::get_if<trading::OrderAckEvent>(
                      &record.event)) {
            audit.kind = AuditKind::kAck;
            audit.order_id = ack->order_id;
            audit.maker_account_id = ack->account_id;
            audit.price = ack->price;
            audit.qty = ack->qty;
          } else if (const auto* trade =
                         std::get_if<trading::TradeEvent>(
                             &record.event)) {
            audit.kind = AuditKind::kTrade;
            audit.trade_id = trade->trade_id;
            audit.maker_order_id = trade->maker_order_id;
            audit.taker_order_id = trade->taker_order_id;
            audit.maker_account_id =
                trade->maker_account_id;
            audit.taker_account_id =
                trade->taker_account_id;
            audit.price = trade->exec_price;
            audit.qty = trade->exec_qty;
          } else if (const auto* canceled =
                         std::get_if<
                             trading::OrderCanceledEvent>(
                             &record.event)) {
            audit.kind = AuditKind::kCanceled;
            audit.order_id = canceled->order_id;
            audit.maker_account_id = canceled->account_id;
          } else if (const auto* rejected =
                         std::get_if<
                             trading::OrderRejectedEvent>(
                             &record.event)) {
            audit.kind = AuditKind::kRejected;
            audit.order_id = rejected->order_id;
            audit.maker_account_id = rejected->account_id;
            audit.price = rejected->price;
            audit.qty = rejected->qty;
          }
          WriteAll(
              output_fd,
              std::span<const std::byte>(
                  reinterpret_cast<const std::byte*>(&audit),
                  sizeof(audit)));
          return true;
        });
    WriteText(output_fd, "READY drop-copy\n");
    while (!StopRequested(control_fd, 10)) {
      if (tap.PollOne() ==
          order::DropCopyPollStatus::kEmpty) {
        std::this_thread::sleep_for(100us);
      }
    }
    return 0;
  } catch (const std::exception& error) {
    WriteText(
        output_fd,
        std::string("ERROR ") + error.what() + "\n");
    return 1;
  }
}

std::optional<std::uint64_t> JsonUInt(
    const std::string& json, std::string_view key) {
  const std::string marker =
      "\"" + std::string(key) + "\":";
  const std::size_t begin = json.find(marker);
  if (begin == std::string::npos) {
    return std::nullopt;
  }
  const std::size_t offset = begin + marker.size();
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(
      json.data() + offset,
      json.data() + json.size(), value);
  if (error != std::errc{}) {
    return std::nullopt;
  }
  static_cast<void>(end);
  return value;
}

std::string JournalName(std::string_view suffix) {
  static std::atomic<std::uint32_t> next{0};
  return "/tradeengine_f55_" +
         std::to_string(::getpid()) + "_" +
         std::to_string(next.fetch_add(1)) + "_" +
         std::string(suffix);
}

bool SuccessfulExit(int status) {
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

TEST(GatewayE2ETest,
     ExternalStopOrderTriggersAndClosesGatewayDropCopyLoop) {
  ::signal(SIGPIPE, SIG_IGN);
  ShmFile order_journal(
      JournalName("ord"),
      event_bus::kShmSlotSize<trading::OrderCommand>, 256);
  ShmFile feed_journal(
      JournalName("md"),
      event_bus::kShmSlotSize<trading::MarketFeedFrame>, 256);
  ShmFile report_journal(
      JournalName("rpt"),
      event_bus::kShmSlotSize<trading::MatchEvent>, 256);
  ASSERT_TRUE(order_journal.valid());
  ASSERT_TRUE(feed_journal.valid());
  ASSERT_TRUE(report_journal.valid());

  ChildProcess core = SpawnWorker(
      [&](int control_fd, int output_fd) {
        return RunCore(
            order_journal.name, feed_journal.name,
            report_journal.name, control_fd, output_fd);
      });
  ASSERT_TRUE(core.valid());
  std::string line;
  ASSERT_TRUE(core.ReadLine(&line, 3s)) << line;
  ASSERT_EQ(line, "READY core");

  ChildProcess drop_copy = SpawnWorker(
      [&](int control_fd, int output_fd) {
        return RunDropCopy(
            report_journal.name, control_fd, output_fd);
      });
  ASSERT_TRUE(drop_copy.valid());
  ASSERT_TRUE(drop_copy.ReadLine(&line, 3s)) << line;
  ASSERT_EQ(line, "READY drop-copy");

  ChildProcess gateway = SpawnWorker(
      [&](int control_fd, int output_fd) {
        return RunGateway(
            order_journal.name, feed_journal.name,
            report_journal.name, control_fd, output_fd);
      });
  ASSERT_TRUE(gateway.valid());
  ASSERT_TRUE(gateway.ReadLine(&line, 3s)) << line;
  const std::string gateway_prefix = "READY ";
  ASSERT_EQ(line.rfind(gateway_prefix, 0), 0U) << line;
  std::uint16_t order_port = 0;
  std::uint16_t multicast_port = 0;
  std::uint16_t market_tcp_port = 0;
  {
    const char* begin = line.c_str() + gateway_prefix.size();
    char* end = nullptr;
    const unsigned long parsed_order = std::strtoul(begin, &end, 10);
    ASSERT_NE(end, begin);
    order_port = static_cast<std::uint16_t>(parsed_order);
    const char* multicast_begin = end;
    const unsigned long parsed_multicast =
        std::strtoul(multicast_begin, &end, 10);
    ASSERT_NE(end, multicast_begin);
    ASSERT_GT(parsed_multicast, 0UL);
    multicast_port =
        static_cast<std::uint16_t>(parsed_multicast);
    const char* tcp_begin = end;
    const unsigned long parsed_tcp =
        std::strtoul(tcp_begin, &end, 10);
    ASSERT_NE(end, tcp_begin);
    ASSERT_GT(parsed_tcp, 0UL);
    market_tcp_port =
        static_cast<std::uint16_t>(parsed_tcp);
  }

  const std::string scripts =
      GATEWAY_SOURCE_DIR "/scripts/";
  ChildProcess bot = SpawnPython({
      GATEWAY_TEST_PYTHON,
      scripts + "stop_order_bot.py",
      "--multicast-group", std::string(kMulticastGroup),
      "--multicast-port", std::to_string(multicast_port),
      "--multicast-interface",
      std::string(kMulticastInterface),
      "--market-host", "127.0.0.1",
      "--market-tcp-port", std::to_string(market_tcp_port),
      "--symbol-id", std::to_string(kSymbolId),
      "--trigger-source", "trade",
      "--trigger-condition", "above",
      "--stop-price", std::to_string(kPrice),
      "--order-host", "127.0.0.1",
      "--order-port", std::to_string(order_port),
      "--session-id", std::to_string(kBotSession),
      "--username", "trader",
      "--password", "secret",
      "--account-id", std::to_string(kBotAccount),
      "--side", "buy",
      "--order-type", "limit",
      "--price", std::to_string(kPrice),
      "--qty", "5",
      "--request-id", "9000",
      "--client-order-id", "stop-bot",
      "--timeout", "10",
  });
  ASSERT_TRUE(bot.valid());
  ASSERT_TRUE(bot.ReadLine(&line, 5s)) << line;
  EXPECT_NE(line.find("\"event\":\"ready\""), std::string::npos)
      << line;

  auto run_client = [&](std::vector<std::string> arguments,
                        std::string* output) {
    ChildProcess client =
        SpawnPython(std::move(arguments));
    if (!client.valid()) {
      return false;
    }
    int status = 0;
    if (!client.CollectUntilExit(8s, output, &status)) {
      return false;
    }
    return SuccessfulExit(status);
  };

  std::string seller_output;
  ASSERT_TRUE(run_client(
      {
          GATEWAY_TEST_PYTHON,
          scripts + "mock_client.py",
          "--host", "127.0.0.1",
          "--port", std::to_string(order_port),
          "--session-id", std::to_string(kSellerSession),
          "--username", "trader",
          "--password", "secret",
          "--account-id", std::to_string(kSellerAccount),
          "--symbol-id", std::to_string(kSymbolId),
          "--side", "sell",
          "--order-type", "limit",
          "--price", std::to_string(kPrice),
          "--qty", "20",
          "--request-id", "1000",
          "--client-order-id", "seller",
          "--wait", "ack",
          "--timeout", "8",
      },
      &seller_output))
      << seller_output;
  EXPECT_NE(seller_output.find("\"status\":\"ok\""),
            std::string::npos)
      << seller_output;
  EXPECT_NE(seller_output.find("\"exec_type\":\"ack\""),
            std::string::npos)
      << seller_output;

  std::string buyer_output;
  ASSERT_TRUE(run_client(
      {
          GATEWAY_TEST_PYTHON,
          scripts + "mock_client.py",
          "--host", "127.0.0.1",
          "--port", std::to_string(order_port),
          "--session-id", std::to_string(kBuyerSession),
          "--username", "trader",
          "--password", "secret",
          "--account-id", std::to_string(kBuyerAccount),
          "--symbol-id", std::to_string(kSymbolId),
          "--side", "buy",
          "--order-type", "limit",
          "--price", std::to_string(kPrice),
          "--qty", "1",
          "--request-id", "2000",
          "--client-order-id", "price-seed",
          "--wait", "fill",
          "--timeout", "8",
      },
      &buyer_output))
      << buyer_output;
  EXPECT_NE(buyer_output.find("\"status\":\"ok\""),
            std::string::npos)
      << buyer_output;
  EXPECT_NE(buyer_output.find("\"exec_type\":\"fill\""),
            std::string::npos)
      << buyer_output;
  EXPECT_NE(buyer_output.find("\"exec_qty\":1"),
            std::string::npos)
      << buyer_output;

  std::string bot_output;
  int bot_status = 0;
  ASSERT_TRUE(bot.CollectUntilExit(
      10s, &bot_output, &bot_status))
      << bot_output;
  ASSERT_TRUE(SuccessfulExit(bot_status)) << bot_output;
  EXPECT_NE(bot_output.find("\"status\":\"ok\""),
            std::string::npos)
      << bot_output;
  EXPECT_NE(
      bot_output.find("\"trigger_price\":10000"),
      std::string::npos)
      << bot_output;
  EXPECT_NE(bot_output.find("\"exec_type\":\"fill\""),
            std::string::npos)
      << bot_output;
  const std::optional<std::uint64_t> bot_order_id =
      JsonUInt(bot_output, "order_id");
  const std::optional<std::uint64_t> bot_trade_id =
      JsonUInt(bot_output, "trade_id");
  ASSERT_TRUE(bot_order_id.has_value()) << bot_output;
  ASSERT_TRUE(bot_trade_id.has_value()) << bot_output;

  bool saw_bot_ack = false;
  bool saw_bot_fill = false;
  std::size_t trade_count = 0;
  const auto audit_deadline =
      std::chrono::steady_clock::now() + 8s;
  while ((!saw_bot_ack || !saw_bot_fill || trade_count < 2) &&
         std::chrono::steady_clock::now() < audit_deadline) {
    AuditRecord audit;
    if (!drop_copy.ReadExact(&audit, 500ms)) {
      continue;
    }
    if (audit.kind == AuditKind::kAck &&
        audit.order_id == *bot_order_id) {
      saw_bot_ack = true;
    }
    if (audit.kind == AuditKind::kTrade) {
      ++trade_count;
      if (audit.taker_account_id == kBotAccount &&
          audit.taker_order_id == *bot_order_id &&
          audit.trade_id == *bot_trade_id &&
          audit.price == kPrice && audit.qty == 5) {
        saw_bot_fill = true;
      }
    }
  }
  EXPECT_TRUE(saw_bot_ack);
  EXPECT_TRUE(saw_bot_fill);
  EXPECT_GE(trade_count, 2U);

  EXPECT_TRUE(gateway.SendStop());
  EXPECT_TRUE(gateway.WaitForExit(3s));
  EXPECT_TRUE(core.SendStop());
  EXPECT_TRUE(core.WaitForExit(3s));
  EXPECT_TRUE(drop_copy.SendStop());
  EXPECT_TRUE(drop_copy.WaitForExit(3s));
}

}  // namespace
