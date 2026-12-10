#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "matchcore/persist/kv_snapshot_store.h"
#include "omsledger/clearing/ledger_records.h"
#include "omsledger/clearing/eod_reconciler.h"
#include "omsledger/clearing/settlement_engine.h"
#include "pd.pb.h"
#include "raftkv/common/status.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/rpc_client.h"
#include "raftpd/common/pd_methods.h"
#include "raftpd/metadata/id_allocator.h"
#include "tradebridge/audit/system_invariant_auditor.h"
#include "tradebridge/replay/ashare_replay_driver.h"
#include "tradebridge/runtime/recovery_orchestrator.h"
#include "tradebridge/runtime/trading_runtime.h"

namespace {

using namespace std::chrono_literals;

constexpr trading::AccountId kBuyerAccount = 1;
constexpr trading::AccountId kSellerAccount = 2;
constexpr trading::SymbolId kDefaultSymbolId = 7;
constexpr std::int64_t kBuyerInitialCash = 1'000'000'000'000'000;
constexpr std::size_t kDefaultOrderCount = 10'000;
constexpr std::size_t kBatchPairs = 250;
constexpr std::uint32_t kLedgerAttempts = 4'000;

struct Options {
  std::string pd_endpoints{"127.0.0.1:19001"};
  std::string proxy_host{"127.0.0.1"};
  std::uint16_t proxy_port{16379};
  std::string kv_host{"127.0.0.1"};
  std::uint16_t kv_port{24001};
  std::filesystem::path database_path{
      "/home/hanwen/quant/data/databases/quant.duckdb"};
  std::chrono::year_month_day start_date{
      std::chrono::year{2026} / 9 / 21};
  std::chrono::year_month_day end_date{
      std::chrono::year{2026} / 9 / 30};
  std::string stock_code{"SH600000"};
  trading::SymbolId symbol_id{kDefaultSymbolId};
  std::size_t order_count{kDefaultOrderCount};
  std::filesystem::path result_file{
      "results/20261210-6.json"};
  bool probe_pd{false};
  bool chaos_mode{false};
  bool chaos_stage2{false};
  std::size_t order_start{0};
  std::size_t stage1_end{0};
  std::size_t leader_fault_order{0};
  std::size_t snapshot_interval{1024};
  std::filesystem::path leader_fault_ready;
  std::filesystem::path leader_fault_done;
  std::filesystem::path process_crash_ready;
};

struct Summary {
  std::size_t accounts_loaded{0};
  std::size_t orders_submitted{0};
  std::size_t orders_accepted{0};
  std::size_t trade_count{0};
  std::size_t resumed_order_count{0};
  trading::Qty recovered_trade_qty{0};
  std::uint64_t match_journal_count{0};
  std::uint64_t match_snapshot_count{0};
  bool match_persistence_failed{false};
  bool eod_ok{false};
  std::uint64_t eod_trade_count{0};
  std::int64_t last_feed_seq_num{0};
  tradebridge::TradingRuntimeStats stats;
  tradebridge::SystemAuditReport audit;
};

std::string_view StatusName(oms::OrderPipelineStatus status) {
  switch (status) {
    case oms::OrderPipelineStatus::kAccepted:
      return "accepted";
    case oms::OrderPipelineStatus::kRiskRejected:
      return "risk_rejected";
    case oms::OrderPipelineStatus::kInvalidRequest:
      return "invalid_request";
    case oms::OrderPipelineStatus::kIdempotencyError:
      return "idempotency_error";
    case oms::OrderPipelineStatus::kFeeTermsUnavailable:
      return "fee_terms_unavailable";
    case oms::OrderPipelineStatus::kInvalidRiskDecision:
      return "invalid_risk_decision";
    case oms::OrderPipelineStatus::kStoreError:
      return "store_error";
    case oms::OrderPipelineStatus::kPublishError:
      return "publish_error";
  }
  return "unknown";
}

template <typename Value>
bool ParseNumber(std::string_view text, Value* output) {
  if (output == nullptr || text.empty()) {
    return false;
  }
  Value parsed{};
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (error != std::errc{} || end != text.data() + text.size()) {
    return false;
  }
  *output = parsed;
  return true;
}

bool ParseDate(std::string_view text,
               std::chrono::year_month_day* output) {
  if (output == nullptr || text.size() != 10 || text[4] != '-' ||
      text[7] != '-') {
    return false;
  }
  int year = 0;
  unsigned month = 0;
  unsigned day = 0;
  if (!ParseNumber(text.substr(0, 4), &year) ||
      !ParseNumber(text.substr(5, 2), &month) ||
      !ParseNumber(text.substr(8, 2), &day)) {
    return false;
  }
  const std::chrono::year_month_day date{
      std::chrono::year{year}, std::chrono::month{month},
      std::chrono::day{day}};
  if (!date.ok()) {
    return false;
  }
  *output = date;
  return true;
}

std::uint16_t ParsePort(std::string_view endpoint) {
  const std::size_t separator = endpoint.rfind(':');
  std::uint16_t port = 0;
  if (separator == std::string_view::npos ||
      !ParseNumber(endpoint.substr(separator + 1), &port) ||
      port == 0) {
    throw std::invalid_argument("无效服务地址: " +
                                std::string(endpoint));
  }
  return port;
}

std::string ParseHost(std::string_view endpoint) {
  const std::size_t separator = endpoint.rfind(':');
  if (separator == std::string_view::npos || separator == 0) {
    throw std::invalid_argument("无效服务地址: " +
                                std::string(endpoint));
  }
  return std::string(endpoint.substr(0, separator));
}

bool WriteMarker(const std::filesystem::path& path,
                 std::string_view content) {
  if (path.empty()) {
    return false;
  }
  std::error_code error;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) {
      return false;
    }
  }
  std::ofstream output(path, std::ios::trunc);
  output << content;
  output.flush();
  return static_cast<bool>(output);
}

bool WaitForMarker(const std::filesystem::path& path,
                   std::chrono::seconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (std::filesystem::exists(path)) {
      return true;
    }
    std::this_thread::sleep_for(20ms);
  }
  return false;
}

std::string DateText(std::chrono::year_month_day date) {
  char buffer[16]{};
  std::snprintf(
      buffer, sizeof(buffer), "%04d%02u%02u",
      static_cast<int>(date.year()),
      static_cast<unsigned>(date.month()),
      static_cast<unsigned>(date.day()));
  return buffer;
}

void PrintUsage(const char* program) {
  std::cerr
      << "usage: " << program << " [options]\n"
      << "  --pd-endpoints=HOST:PORT,...\n"
      << "  --proxy-host=HOST\n"
      << "  --proxy-port=PORT\n"
      << "  --kv-host=HOST\n"
      << "  --kv-port=PORT\n"
      << "  --database=PATH\n"
      << "  --start-date=YYYY-MM-DD\n"
      << "  --end-date=YYYY-MM-DD\n"
      << "  --stock-code=CODE\n"
      << "  --symbol-id=ID\n"
      << "  --orders=N\n"
      << "  --chaos-stage1\n"
      << "  --chaos-stage2\n"
      << "  --order-start=N\n"
      << "  --stage1-end=N\n"
      << "  --leader-fault-order=N\n"
      << "  --snapshot-interval=N\n"
      << "  --leader-fault-ready=PATH\n"
      << "  --leader-fault-done=PATH\n"
      << "  --process-crash-ready=PATH\n"
      << "  --result-file=PATH\n";
}

bool ParseOptions(int argc, char** argv, Options* options) {
  if (options == nullptr) {
    return false;
  }
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    if (argument == "--help") {
      PrintUsage(argv[0]);
      return false;
    }
    if (argument == "--probe-pd") {
      options->probe_pd = true;
      continue;
    }
    if (argument == "--chaos-stage1") {
      options->chaos_mode = true;
      options->chaos_stage2 = false;
      continue;
    }
    if (argument == "--chaos-stage2") {
      options->chaos_mode = true;
      options->chaos_stage2 = true;
      continue;
    }
    const std::size_t separator = argument.find('=');
    if (separator == std::string_view::npos) {
      std::cerr << "缺少参数值: " << argument << '\n';
      return false;
    }
    const std::string_view name = argument.substr(0, separator);
    const std::string_view value = argument.substr(separator + 1);
    if (name == "--pd-endpoints") {
      options->pd_endpoints = std::string(value);
    } else if (name == "--proxy-host") {
      options->proxy_host = std::string(value);
    } else if (name == "--proxy-port") {
      if (!ParseNumber(value, &options->proxy_port) ||
          options->proxy_port == 0) {
        std::cerr << "无效 proxy 端口\n";
        return false;
      }
    } else if (name == "--kv-host") {
      options->kv_host = std::string(value);
    } else if (name == "--kv-port") {
      if (!ParseNumber(value, &options->kv_port) ||
          options->kv_port == 0) {
        std::cerr << "无效 RaftKV 端口\n";
        return false;
      }
    } else if (name == "--database") {
      options->database_path = std::string(value);
    } else if (name == "--start-date") {
      if (!ParseDate(value, &options->start_date)) {
        std::cerr << "无效开始日期\n";
        return false;
      }
    } else if (name == "--end-date") {
      if (!ParseDate(value, &options->end_date)) {
        std::cerr << "无效结束日期\n";
        return false;
      }
    } else if (name == "--stock-code") {
      options->stock_code = std::string(value);
    } else if (name == "--symbol-id") {
      if (!ParseNumber(value, &options->symbol_id) ||
          options->symbol_id == 0) {
        std::cerr << "无效 symbol_id\n";
        return false;
      }
    } else if (name == "--orders") {
      if (!ParseNumber(value, &options->order_count) ||
          options->order_count < 2 ||
          options->order_count % 2 != 0) {
        std::cerr << "订单数必须是大于等于 2 的偶数\n";
        return false;
      }
    } else if (name == "--order-start") {
      if (!ParseNumber(value, &options->order_start) ||
          options->order_start % 2 != 0) {
        std::cerr << "订单起点必须是非负偶数\n";
        return false;
      }
    } else if (name == "--stage1-end") {
      if (!ParseNumber(value, &options->stage1_end) ||
          options->stage1_end % 2 != 0) {
        std::cerr << "Stage 1 终点必须是偶数\n";
        return false;
      }
    } else if (name == "--leader-fault-order") {
      if (!ParseNumber(value, &options->leader_fault_order) ||
          options->leader_fault_order % 2 != 0) {
        std::cerr << "Leader 故障点必须是偶数\n";
        return false;
      }
    } else if (name == "--snapshot-interval") {
      if (!ParseNumber(value, &options->snapshot_interval) ||
          options->snapshot_interval == 0) {
        std::cerr << "快照间隔必须大于 0\n";
        return false;
      }
    } else if (name == "--leader-fault-ready") {
      options->leader_fault_ready = std::string(value);
    } else if (name == "--leader-fault-done") {
      options->leader_fault_done = std::string(value);
    } else if (name == "--process-crash-ready") {
      options->process_crash_ready = std::string(value);
    } else if (name == "--result-file") {
      options->result_file = std::string(value);
    } else {
      std::cerr << "未知参数: " << name << '\n';
      return false;
    }
  }
  if (options->start_date > options->end_date) {
    std::cerr << "开始日期不能晚于结束日期\n";
    return false;
  }
  if (options->stock_code.empty() || options->database_path.empty() ||
      options->result_file.empty()) {
    std::cerr << "数据库、股票代码和结果路径不能为空\n";
    return false;
  }
  if (options->chaos_mode) {
    const bool stage1_invalid =
        !options->chaos_stage2 &&
        (options->order_start != 0 ||
         options->stage1_end <= options->order_start ||
         options->stage1_end > options->order_count ||
         options->leader_fault_order <= options->order_start ||
         options->leader_fault_order >= options->stage1_end ||
         options->leader_fault_ready.empty() ||
         options->leader_fault_done.empty() ||
         options->process_crash_ready.empty());
    const bool stage2_invalid =
        options->chaos_stage2 &&
        (options->order_start == 0 ||
         options->order_start >= options->order_count);
    if (stage1_invalid || stage2_invalid) {
      std::cerr << "混沌阶段参数非法\n";
      return false;
    }
  }
  return true;
}

bool TcpReady(std::string_view host, std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  bool ready = false;
  if (::inet_pton(AF_INET, std::string(host).c_str(),
                  &address.sin_addr) == 1) {
    ready = ::connect(fd, reinterpret_cast<sockaddr*>(&address),
                      sizeof(address)) == 0;
  }
  ::close(fd);
  return ready;
}

class PdRpcPeer {
 public:
  explicit PdRpcPeer(std::string endpoint)
      : endpoint_(std::move(endpoint)),
        host_(ParseHost(endpoint_)),
        port_(ParsePort(endpoint_)) {
    std::promise<raftkv::EventLoop*> ready;
    std::future<raftkv::EventLoop*> future = ready.get_future();
    thread_ = std::thread([this, &ready] {
      auto loop = std::make_unique<raftkv::EventLoop>();
      loop_ = loop.get();
      client_ = std::make_unique<raftkv::RpcClient>(
          loop_, "tradebridge-cluster", host_, port_);
      client_->Connect();
      ready.set_value(loop_);
      loop_->Loop();
      loop_ = nullptr;
      loop.reset();
    });
    loop_ = future.get();
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < deadline) {
      if (client_ != nullptr && client_->Connected()) {
        return;
      }
      std::this_thread::sleep_for(10ms);
    }
    RunSync([this] {
      client_->Disconnect();
      client_.reset();
      loop_->Quit();
    });
    thread_.join();
    throw std::runtime_error("无法连接 RaftPD: " +
                             ParseHost(endpoint) + ":" +
                             std::to_string(port_));
  }

  ~PdRpcPeer() {
    if (!thread_.joinable()) {
      return;
    }
    RunSync([this] {
      client_->Disconnect();
      client_.reset();
      loop_->Quit();
    });
    thread_.join();
  }

  PdRpcPeer(const PdRpcPeer&) = delete;
  PdRpcPeer& operator=(const PdRpcPeer&) = delete;

  bool Allocate(std::uint32_t count, raftpd::proto::AllocIdResponse* output,
                raftkv::Status* status) {
    if (output == nullptr || status == nullptr || count == 0) {
      return false;
    }
    struct Outcome {
      raftkv::Status status;
      raftkv::RpcFrame frame;
    };
    auto promise = std::make_shared<std::promise<Outcome>>();
    std::future<Outcome> future = promise->get_future();
    raftpd::proto::AllocIdRequest request;
    request.set_count(count);
    RunSync([this, request, promise] {
      client_->Call(
          raftpd::kPdAllocIdRpcMethod, request,
          [promise](raftkv::Status call_status,
                    const raftkv::RpcFrame& frame) {
            promise->set_value(
                Outcome{.status = std::move(call_status), .frame = frame});
          },
          3000);
    });
    if (future.wait_for(4s) != std::future_status::ready) {
      *status = raftkv::Status::Timeout("RaftPD AllocId 超时");
      return false;
    }
    Outcome outcome = future.get();
    *status = std::move(outcome.status);
    if (!status->ok() ||
        outcome.frame.method_id != raftpd::kPdAllocIdRpcMethod ||
        outcome.frame.msg_type !=
            static_cast<std::uint8_t>(
                raftkv::RpcMessageType::kResponse) ||
        !output->ParseFromString(outcome.frame.payload)) {
      return false;
    }
    return output->error().empty() && output->count() == count &&
           output->first_id() != 0;
  }

  const std::string& endpoint() const noexcept { return endpoint_; }

 private:
  void RunSync(const std::function<void()>& callback) {
    std::promise<void> done;
    std::future<void> future = done.get_future();
    loop_->RunInLoop([&callback, &done] {
      callback();
      done.set_value();
    });
    future.get();
  }

  std::string endpoint_;
  raftkv::EventLoop* loop_{nullptr};
  std::string host_;
  std::uint16_t port_{0};
  std::unique_ptr<raftkv::RpcClient> client_;
  std::thread thread_;
};

class PdRangeReserver {
 public:
  explicit PdRangeReserver(std::string endpoints) {
    std::size_t begin = 0;
    while (begin <= endpoints.size()) {
      const std::size_t end = endpoints.find(',', begin);
      const std::string endpoint = endpoints.substr(
          begin, end == std::string::npos ? std::string::npos
                                          : end - begin);
      if (!endpoint.empty()) {
        try {
          peers_.push_back(
              std::make_unique<PdRpcPeer>(endpoint));
        } catch (const std::exception& error) {
          std::cerr << "RaftPD 节点暂不可用: " << error.what() << '\n';
        }
      }
      if (end == std::string::npos) {
        break;
      }
      begin = end + 1;
    }
    if (peers_.empty()) {
      throw std::runtime_error("没有可用的 RaftPD 节点");
    }
  }

  raftkv::Status Reserve(std::uint32_t count, std::uint64_t* first_id) {
    if (first_id == nullptr || count == 0) {
      return raftkv::Status::InvalidArgument("号段请求非法");
    }
    std::lock_guard lock(mutex_);
    raftkv::Status last =
        raftkv::Status::IOError("RaftPD 号段暂不可用");
    for (int attempt = 0; attempt < 50; ++attempt) {
      for (const auto& peer : peers_) {
        raftpd::proto::AllocIdResponse response;
        raftkv::Status status;
        if (peer->Allocate(count, &response, &status)) {
          *first_id = response.first_id();
          {
            std::lock_guard lock(error_mutex_);
            leader_endpoint_ = peer->endpoint();
          }
          return raftkv::Status::OK();
        }
        last = std::move(status);
      }
      std::this_thread::sleep_for(20ms);
    }
    if (last.ok()) {
      last = raftkv::Status::IOError("RaftPD 号段响应非法");
    }
    SetError(last.ToString());
    return last;
  }

  std::string Error() const {
    std::lock_guard lock(error_mutex_);
    return error_;
  }

  std::string LeaderEndpoint() const {
    std::lock_guard lock(error_mutex_);
    return leader_endpoint_;
  }

 private:
  void SetError(std::string error) {
    std::lock_guard lock(error_mutex_);
    error_ = std::move(error);
  }

  std::mutex mutex_;
  mutable std::mutex error_mutex_;
  std::string error_;
  std::string leader_endpoint_;
  std::vector<std::unique_ptr<PdRpcPeer>> peers_;
};

std::int64_t FrozenCash(trading::Price price, trading::Qty qty,
                        std::uint32_t fee_rate_ppm) {
  __extension__ typedef __int128 WideInt;
  const WideInt notional = static_cast<WideInt>(price) * qty;
  const WideInt fee =
      (notional * fee_rate_ppm + 999'999) / 1'000'000;
  return static_cast<std::int64_t>(notional + fee);
}

class SerializedLedgerTransaction final : public oms::LedgerTransaction {
 public:
  SerializedLedgerTransaction(
      std::unique_lock<std::mutex> lock,
      std::unique_ptr<oms::LedgerTransaction> transaction)
      : lock_(std::move(lock)), transaction_(std::move(transaction)) {}

  oms::LedgerReadResult Get(std::string_view key) override {
    return transaction_->Get(key);
  }

  bool Put(std::string_view key, std::string value) override {
    return transaction_->Put(key, std::move(value));
  }

  oms::LedgerScanResult ScanPrefix(std::string_view prefix) override {
    return transaction_->ScanPrefix(prefix);
  }

  CommitStatus Commit() override {
    return transaction_->Commit();
  }

 private:
  std::unique_lock<std::mutex> lock_;
  std::unique_ptr<oms::LedgerTransaction> transaction_;
};

// RaftProxy 事务上下文共享同一事件循环，单进程入口串行化事务以避免交叉推进。
class SerializedLedgerFactory final
    : public oms::LedgerTransactionFactory {
 public:
  explicit SerializedLedgerFactory(
      std::unique_ptr<oms::LedgerTransactionFactory> downstream)
      : downstream_(std::move(downstream)) {}

  oms::LedgerOpenResult Begin() override {
    std::unique_lock lock(mutex_);
    oms::LedgerOpenResult opened = downstream_->Begin();
    if (opened.status != oms::LedgerOpenStatus::kOpened ||
        opened.transaction == nullptr) {
      return opened;
    }
    opened.transaction = std::make_unique<SerializedLedgerTransaction>(
        std::move(lock), std::move(opened.transaction));
    return opened;
  }

 private:
  std::mutex mutex_;
  std::unique_ptr<oms::LedgerTransactionFactory> downstream_;
};

class LedgerSnapshotKvClient final
    : public matchcore::SnapshotKvClient {
 public:
  explicit LedgerSnapshotKvClient(
      oms::LedgerTransactionFactory& factory)
      : factory_(factory) {}

  matchcore::SnapshotKvGetStatus Get(
      std::string_view key, std::string* value) override {
    if (value == nullptr) {
      return matchcore::SnapshotKvGetStatus::kError;
    }
    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      oms::LedgerReadResult read = opened.transaction->Get(key);
      if (read.status == oms::LedgerReadStatus::kFound) {
        if (read.value.empty()) {
          return matchcore::SnapshotKvGetStatus::kNotFound;
        }
        *value = std::move(read.value);
        return matchcore::SnapshotKvGetStatus::kOk;
      }
      if (read.status == oms::LedgerReadStatus::kNotFound) {
        return matchcore::SnapshotKvGetStatus::kNotFound;
      }
      std::this_thread::sleep_for(10ms);
    }
    return matchcore::SnapshotKvGetStatus::kError;
  }

  bool Apply(std::span<const matchcore::SnapshotKvMutation>
                 mutations) override {
    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      bool buffered = true;
      for (const matchcore::SnapshotKvMutation& mutation : mutations) {
        const std::string value =
            mutation.type == matchcore::SnapshotKvMutationType::kDelete
                ? std::string{}
                : mutation.value;
        if (mutation.key.empty() ||
            !opened.transaction->Put(mutation.key, value)) {
          buffered = false;
          break;
        }
      }
      if (!buffered) {
        continue;
      }
      switch (opened.transaction->Commit()) {
        case oms::LedgerTransaction::CommitStatus::kCommitted:
          return true;
        case oms::LedgerTransaction::CommitStatus::kRetryable:
        case oms::LedgerTransaction::CommitStatus::kStorageError:
          std::this_thread::sleep_for(10ms);
          break;
      }
    }
    return false;
  }

  bool Scan(
      std::string_view start_key, std::string_view end_key,
      std::vector<matchcore::SnapshotKvEntry>* entries) override {
    if (entries == nullptr || start_key.empty()) {
      return false;
    }
    std::string prefix(start_key);
    if (!end_key.empty()) {
      while (!prefix.empty() && !end_key.starts_with(prefix)) {
        prefix.pop_back();
      }
    }
    if (prefix.empty()) {
      return false;
    }

    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      oms::LedgerScanResult scanned =
          opened.transaction->ScanPrefix(prefix);
      if (scanned.status != oms::LedgerScanStatus::kOk) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      std::vector<matchcore::SnapshotKvEntry> loaded;
      for (oms::LedgerStoredEntry& entry : scanned.entries) {
        if (entry.key < start_key ||
            (!end_key.empty() && entry.key >= end_key) ||
            entry.value.empty()) {
          continue;
        }
        loaded.push_back({
            .key = std::move(entry.key),
            .value = std::move(entry.value),
        });
      }
      *entries = std::move(loaded);
      return true;
    }
    return false;
  }

 private:
  oms::LedgerTransactionFactory& factory_;
};

class PersistentIdempotencyStore final : public oms::IdempotencyStore {
 public:
  explicit PersistentIdempotencyStore(
      oms::LedgerTransactionFactory& factory)
      : factory_(factory) {}

  oms::IdempotencyReadStatus Get(
      std::string_view key, std::string* value) override {
    std::string last_error;
    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        last_error = opened.message;
        if (opened.status == oms::LedgerOpenStatus::kRetryable) {
          std::this_thread::sleep_for(10ms);
          continue;
        }
        SetError("无法开启幂等读取事务: " + opened.message);
        return oms::IdempotencyReadStatus::kError;
      }
      const oms::LedgerReadResult read =
          opened.transaction->Get(key);
      if (read.status == oms::LedgerReadStatus::kFound) {
        if (value != nullptr) {
          *value = read.value;
        }
        return oms::IdempotencyReadStatus::kFound;
      }
      if (read.status == oms::LedgerReadStatus::kRetryable) {
        last_error = read.message;
        std::this_thread::sleep_for(10ms);
        continue;
      }
      if (read.status == oms::LedgerReadStatus::kNotFound) {
        return oms::IdempotencyReadStatus::kNotFound;
      }
      if (read.status == oms::LedgerReadStatus::kStorageError) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      SetError("幂等记录读取状态非法");
      return oms::IdempotencyReadStatus::kError;
    }
    SetError("幂等读取重试耗尽: " + last_error);
    return oms::IdempotencyReadStatus::kError;
  }

  oms::IdempotencyInsertStatus PutIfAbsent(
      std::string_view key, std::string_view value,
      std::string* existing_value) override {
    std::lock_guard lock(mutex_);
    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        SetError("无法开启 Working 事务: " + opened.message);
        std::this_thread::sleep_for(10ms);
        continue;
      }
      oms::LedgerTransaction& transaction = *opened.transaction;
      const oms::LedgerReadResult read = transaction.Get(key);
      if (read.status == oms::LedgerReadStatus::kFound) {
        if (existing_value != nullptr) {
          *existing_value = read.value;
        }
        return oms::IdempotencyInsertStatus::kAlreadyExists;
      }
      if (read.status != oms::LedgerReadStatus::kNotFound) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      if (!transaction.Put(key, std::string(value))) {
        continue;
      }
      switch (transaction.Commit()) {
        case oms::LedgerTransaction::CommitStatus::kCommitted:
          return oms::IdempotencyInsertStatus::kInserted;
        case oms::LedgerTransaction::CommitStatus::kRetryable:
          std::this_thread::sleep_for(10ms);
          break;
        case oms::LedgerTransaction::CommitStatus::kStorageError:
          std::this_thread::sleep_for(10ms);
          break;
      }
    }
    SetError("幂等写入重试耗尽");
    return oms::IdempotencyInsertStatus::kError;
  }

  std::string Error() const {
    std::lock_guard lock(error_mutex_);
    return error_;
  }

 private:
  void SetError(std::string error) {
    std::lock_guard lock(error_mutex_);
    error_ = std::move(error);
  }

  oms::LedgerTransactionFactory& factory_;
  std::mutex mutex_;
  mutable std::mutex error_mutex_;
  std::string error_;
};

class PersistentConfigClient final : public riskgate::RiskConfigKvClient {
 public:
  explicit PersistentConfigClient(
      oms::LedgerTransactionFactory& factory)
      : factory_(factory) {}

  riskgate::ConfigKvGetStatus Get(
      std::string_view key, std::string* value) override {
    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      const oms::LedgerReadResult read =
          opened.transaction->Get(key);
      if (read.status == oms::LedgerReadStatus::kFound) {
        if (value != nullptr) {
          *value = read.value;
        }
        return riskgate::ConfigKvGetStatus::kOk;
      }
      if (read.status == oms::LedgerReadStatus::kNotFound) {
        return riskgate::ConfigKvGetStatus::kNotFound;
      }
      if (read.status == oms::LedgerReadStatus::kStorageError) {
        return riskgate::ConfigKvGetStatus::kError;
      }
      std::this_thread::sleep_for(10ms);
    }
    return riskgate::ConfigKvGetStatus::kError;
  }

  bool Put(std::string_view key, std::string_view value) override {
    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      if (!opened.transaction->Put(key, std::string(value))) {
        continue;
      }
      switch (opened.transaction->Commit()) {
        case oms::LedgerTransaction::CommitStatus::kCommitted:
          return true;
        case oms::LedgerTransaction::CommitStatus::kRetryable:
          std::this_thread::sleep_for(10ms);
          break;
        case oms::LedgerTransaction::CommitStatus::kStorageError:
          return false;
      }
    }
    return false;
  }

 private:
  oms::LedgerTransactionFactory& factory_;
};

class ZeroFeeProvider final : public oms::OrderFeeTermsProvider {
 public:
  std::optional<trading::OrderFeeTerms> Resolve(
      const trading::OrderCommand&) override {
    return trading::OrderFeeTerms{};
  }
};

class RaftTradeIdAllocator final
    : public matchcore::TradeIdRangeAllocator {
 public:
  explicit RaftTradeIdAllocator(raftpd::IdAllocator& allocator)
      : allocator_(allocator) {}

  bool Acquire(std::size_t min_count,
               matchcore::TradeIdRange& output) override {
    if (min_count == 0 ||
        min_count > std::numeric_limits<std::uint32_t>::max()) {
      return false;
    }
    std::uint64_t first_id = 0;
    std::uint64_t last_id = 0;
    if (!allocator_
             .AllocateRange(static_cast<std::uint32_t>(min_count),
                            &first_id, &last_id)
             .ok() ||
        first_id == 0 || last_id < first_id ||
        last_id - first_id + 1 != min_count ||
        (last_id_ != 0 && first_id <= last_id_)) {
      return false;
    }
    last_id_ = last_id;
    output = {.first = first_id, .last = last_id};
    return true;
  }

 private:
  raftpd::IdAllocator& allocator_;
  trading::TradeId last_id_{0};
};

class PersistentWorkingStore final : public oms::OrderWorkingStore {
 public:
  explicit PersistentWorkingStore(
      oms::LedgerTransactionFactory& factory)
      : factory_(factory) {}

  raftproxy::Task<oms::OrderCommitStatus> CommitWorking(
      const oms::WorkingOrderCommit& commit) override {
    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      oms::LedgerTransaction& transaction = *opened.transaction;
      if (commit.command.side == trading::Side::kBuy) {
        const oms::LedgerReadResult read =
            transaction.Get(oms::BalanceKey(commit.command.account_id));
        oms::AccountBalanceRecord balance;
        if (read.status == oms::LedgerReadStatus::kRetryable ||
            read.status == oms::LedgerReadStatus::kNotFound) {
          SetError("卖单持仓暂不可读: " + read.message);
          std::this_thread::sleep_for(10ms);
          continue;
        }
        if (read.status != oms::LedgerReadStatus::kFound ||
            !oms::DecodeAccountBalance(read.value, balance) ||
            commit.frozen_cash < 0 ||
            balance.available_cash < commit.frozen_cash) {
          SetError("买单账户余额读取或冻结校验失败");
          co_return oms::OrderCommitStatus::kError;
        }
        balance.available_cash -= commit.frozen_cash;
        balance.frozen_cash += commit.frozen_cash;
        ++balance.version;
        if (!transaction.Put(
                oms::BalanceKey(commit.command.account_id),
                oms::EncodeAccountBalance(balance))) {
          SetError("买单账户余额写缓冲失败");
          co_return oms::OrderCommitStatus::kError;
        }
      } else {
        const oms::LedgerReadResult read = transaction.Get(
            oms::PositionKey(commit.command.account_id,
                             commit.command.symbol_id));
        oms::PositionRecord position;
        if (read.status == oms::LedgerReadStatus::kRetryable ||
            read.status == oms::LedgerReadStatus::kNotFound) {
          SetError("卖单持仓暂不可读: " + read.message);
          std::this_thread::sleep_for(10ms);
          continue;
        }
        if (read.status != oms::LedgerReadStatus::kFound ||
            !oms::DecodePosition(read.value, position) ||
            position.available_qty < commit.command.qty) {
          SetError("卖单持仓读取或冻结校验失败");
          co_return oms::OrderCommitStatus::kError;
        }
        position.available_qty -= commit.command.qty;
        position.frozen_qty += commit.command.qty;
        if (!transaction.Put(
                oms::PositionKey(commit.command.account_id,
                                 commit.command.symbol_id),
                oms::EncodePosition(position))) {
          SetError("卖单持仓写缓冲失败");
          co_return oms::OrderCommitStatus::kError;
        }
      }

      const oms::OrderRecord order{
          .order_id = commit.command.order_id,
          .account_id = commit.command.account_id,
          .symbol_id = commit.command.symbol_id,
          .side = commit.command.side,
          .status = oms::OrderLedgerStatus::kWorking,
          .orig_freeze_price =
              commit.command.side == trading::Side::kBuy
                  ? commit.orig_freeze_price
                  : 0,
          .leaves_qty = commit.command.qty,
          .cum_qty = 0,
          .cumulative_notional = 0,
          .avg_price = 0,
          .total_fee = 0,
          .fee_terms = commit.fee_terms,
      };
      if (!transaction.Put(oms::OrderKey(order.order_id),
                           oms::EncodeOrder(order))) {
        SetError("订单记录写缓冲失败");
        co_return oms::OrderCommitStatus::kError;
      }
      switch (transaction.Commit()) {
        case oms::LedgerTransaction::CommitStatus::kCommitted:
          co_return oms::OrderCommitStatus::kCommitted;
        case oms::LedgerTransaction::CommitStatus::kRetryable:
          std::this_thread::sleep_for(10ms);
          break;
        case oms::LedgerTransaction::CommitStatus::kStorageError:
          SetError("Working 事务提交返回存储错误");
          co_return oms::OrderCommitStatus::kError;
      }
    }
    if (Error().empty()) {
      SetError("Working 事务重试耗尽");
    }
    co_return oms::OrderCommitStatus::kError;
  }

  std::string Error() const {
    std::lock_guard lock(error_mutex_);
    return error_;
  }

 private:
  void SetError(std::string error) {
    std::lock_guard lock(error_mutex_);
    error_ = std::move(error);
  }

  oms::LedgerTransactionFactory& factory_;
  mutable std::mutex error_mutex_;
  std::string error_;
};

class PersistentReportSink final : public oms::ReportTransactionSink {
 public:
  explicit PersistentReportSink(
      oms::LedgerTransactionFactory& factory)
      : factory_(factory), settlement_(factory) {}

  bool CommitOrderEvent(const oms::OrderEventCommit& commit) override {
    if (const auto* canceled =
            std::get_if<trading::OrderCanceledEvent>(&commit.event)) {
      return CommitCancel(*canceled);
    }
    if (const auto* rejected =
            std::get_if<trading::OrderRejectedEvent>(&commit.event)) {
      return CommitRejected(*rejected);
    }
    return true;
  }

  bool SettleTrade(const oms::TradeSettlementRequest& request) override {
    return settlement_.Settle(request).ok();
  }

 private:
  bool CommitCancel(const trading::OrderCanceledEvent& canceled) {
    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      oms::LedgerTransaction& transaction = *opened.transaction;
      const oms::LedgerReadResult read =
          transaction.Get(oms::OrderKey(canceled.order_id));
      oms::OrderRecord order;
      if (read.status != oms::LedgerReadStatus::kFound ||
          !oms::DecodeOrder(read.value, order) ||
          order.leaves_qty != canceled.canceled_qty) {
        return false;
      }
      if (order.side == trading::Side::kBuy) {
        const oms::LedgerReadResult balance_read =
            transaction.Get(oms::BalanceKey(order.account_id));
        oms::AccountBalanceRecord balance;
        const std::int64_t released = FrozenCash(
            order.orig_freeze_price, order.leaves_qty,
            order.fee_terms.ConservativeFeeRatePpm());
        if (balance_read.status != oms::LedgerReadStatus::kFound ||
            !oms::DecodeAccountBalance(balance_read.value, balance) ||
            balance.frozen_cash < released) {
          return false;
        }
        balance.frozen_cash -= released;
        balance.available_cash += released;
        ++balance.version;
        if (!transaction.Put(oms::BalanceKey(order.account_id),
                             oms::EncodeAccountBalance(balance))) {
          return false;
        }
      } else {
        const oms::LedgerReadResult position_read = transaction.Get(
            oms::PositionKey(order.account_id, order.symbol_id));
        oms::PositionRecord position;
        if (position_read.status != oms::LedgerReadStatus::kFound ||
            !oms::DecodePosition(position_read.value, position) ||
            position.frozen_qty < order.leaves_qty) {
          return false;
        }
        position.frozen_qty -= order.leaves_qty;
        position.available_qty += order.leaves_qty;
        if (!transaction.Put(
                oms::PositionKey(order.account_id, order.symbol_id),
                oms::EncodePosition(position))) {
          return false;
        }
      }
      order.status = oms::OrderLedgerStatus::kCanceled;
      order.leaves_qty = 0;
      if (!transaction.Put(oms::OrderKey(order.order_id),
                           oms::EncodeOrder(order))) {
        return false;
      }
      switch (transaction.Commit()) {
        case oms::LedgerTransaction::CommitStatus::kCommitted:
          return true;
        case oms::LedgerTransaction::CommitStatus::kRetryable:
          std::this_thread::sleep_for(10ms);
          break;
        case oms::LedgerTransaction::CommitStatus::kStorageError:
          return false;
      }
    }
    return false;
  }

  bool CommitRejected(const trading::OrderRejectedEvent& rejected) {
    for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
         ++attempt) {
      oms::LedgerOpenResult opened = factory_.Begin();
      if (opened.status != oms::LedgerOpenStatus::kOpened ||
          opened.transaction == nullptr) {
        std::this_thread::sleep_for(10ms);
        continue;
      }
      const oms::LedgerReadResult read =
          opened.transaction->Get(oms::OrderKey(rejected.order_id));
      if (read.status == oms::LedgerReadStatus::kNotFound) {
        return true;
      }
      oms::OrderRecord order;
      if (read.status != oms::LedgerReadStatus::kFound ||
          !oms::DecodeOrder(read.value, order)) {
        return false;
      }
      order.status = oms::OrderLedgerStatus::kRejected;
      order.leaves_qty = 0;
      if (!opened.transaction->Put(oms::OrderKey(order.order_id),
                                   oms::EncodeOrder(order))) {
        return false;
      }
      switch (opened.transaction->Commit()) {
        case oms::LedgerTransaction::CommitStatus::kCommitted:
          return true;
        case oms::LedgerTransaction::CommitStatus::kRetryable:
          std::this_thread::sleep_for(10ms);
          break;
        case oms::LedgerTransaction::CommitStatus::kStorageError:
          return false;
      }
    }
    return false;
  }

  oms::LedgerTransactionFactory& factory_;
  oms::SettlementEngine settlement_;
};

class EmptySnapshotBackend final : public matchcore::SnapshotBackend {
 public:
  bool SaveSnapshot(trading::SymbolId,
                    std::uint64_t,
                    trading::SeqNum,
                    trading::SeqNum,
                    std::span<const matchcore::OrderSnapshot>) override {
    return true;
  }

  bool CleanupOldSnapshot(trading::SymbolId,
                          std::uint64_t) override {
    return true;
  }

  bool AppendJournal(trading::SymbolId,
                     trading::SeqNum,
                     std::span<const std::byte>) override {
    return true;
  }

  bool LoadLatest(trading::SymbolId,
                  matchcore::SnapshotMetadata* metadata,
                  std::vector<matchcore::OrderSnapshot>* orders,
                  std::vector<matchcore::JournalEntry>* journal) override {
    if (metadata == nullptr || orders == nullptr || journal == nullptr) {
      return false;
    }
    *metadata = {};
    orders->clear();
    journal->clear();
    return true;
  }
};

class MemoryLedgerFactory;

class MemoryLedgerTransaction final : public oms::LedgerTransaction {
 public:
  MemoryLedgerTransaction(
      MemoryLedgerFactory& factory,
      std::unique_lock<std::mutex> lock)
      : factory_(factory), lock_(std::move(lock)) {}

  oms::LedgerReadResult Get(std::string_view key) override;
  bool Put(std::string_view key, std::string value) override;
  oms::LedgerScanResult ScanPrefix(std::string_view prefix) override;
  CommitStatus Commit() override;

 private:
  MemoryLedgerFactory& factory_;
  std::unique_lock<std::mutex> lock_;
  std::map<std::string, std::string> writes_;
};

class MemoryLedgerFactory final
    : public oms::LedgerTransactionFactory {
 public:
  oms::LedgerOpenResult Begin() override {
    std::unique_lock lock(mutex_);
    return {
        .status = oms::LedgerOpenStatus::kOpened,
        .message = {},
        .transaction = std::make_unique<MemoryLedgerTransaction>(
            *this, std::move(lock)),
    };
  }

 private:
  friend class MemoryLedgerTransaction;
  std::mutex mutex_;
  std::map<std::string, std::string> entries_;
};

oms::LedgerReadResult MemoryLedgerTransaction::Get(
    std::string_view key) {
  const std::string copied(key);
  const auto local = writes_.find(copied);
  if (local != writes_.end()) {
    return {
        .status = oms::LedgerReadStatus::kFound,
        .value = local->second,
        .message = {},
    };
  }
  const auto stored = factory_.entries_.find(copied);
  return stored == factory_.entries_.end()
             ? oms::LedgerReadResult{
                   .status = oms::LedgerReadStatus::kNotFound,
                   .value = {},
                   .message = {},
               }
             : oms::LedgerReadResult{
                   .status = oms::LedgerReadStatus::kFound,
                   .value = stored->second,
                   .message = {},
               };
}

bool MemoryLedgerTransaction::Put(
    std::string_view key, std::string value) {
  writes_.insert_or_assign(std::string(key), std::move(value));
  return true;
}

oms::LedgerScanResult MemoryLedgerTransaction::ScanPrefix(
    std::string_view prefix) {
  oms::LedgerScanResult result{
      .status = oms::LedgerScanStatus::kOk,
      .entries = {},
      .message = {},
  };
  for (const auto& [key, value] : factory_.entries_) {
    if (!key.starts_with(prefix)) {
      continue;
    }
    const auto write = writes_.find(key);
    result.entries.push_back({
        .key = key,
        .value = write == writes_.end() ? value : write->second,
    });
  }
  for (const auto& [key, value] : writes_) {
    if (key.starts_with(prefix) &&
        !factory_.entries_.contains(key)) {
      result.entries.push_back({.key = key, .value = value});
    }
  }
  return result;
}

oms::LedgerTransaction::CommitStatus
MemoryLedgerTransaction::Commit() {
  for (const auto& [key, value] : writes_) {
    factory_.entries_.insert_or_assign(key, value);
  }
  writes_.clear();
  return CommitStatus::kCommitted;
}

bool SeedLedger(oms::LedgerTransactionFactory& factory,
                trading::SymbolId symbol_id,
                trading::Price price,
                trading::Qty seller_qty,
                std::string* error) {
  std::string last_error;
  for (std::uint32_t attempt = 0; attempt < kLedgerAttempts;
       ++attempt) {
    oms::LedgerOpenResult opened = factory.Begin();
    if (opened.status != oms::LedgerOpenStatus::kOpened ||
        opened.transaction == nullptr) {
      last_error = opened.message;
      std::this_thread::sleep_for(10ms);
      continue;
    }
    oms::LedgerTransaction& transaction = *opened.transaction;
    std::vector<std::string> keys = {
        oms::BalanceKey(kBuyerAccount),
        oms::BalanceKey(kSellerAccount),
        oms::PositionKey(kBuyerAccount, symbol_id),
        oms::PositionKey(kSellerAccount, symbol_id),
    };
    std::size_t found = 0;
    for (const std::string& key : keys) {
      const oms::LedgerReadResult read = transaction.Get(key);
      if (read.status == oms::LedgerReadStatus::kFound) {
        ++found;
      } else if (read.status != oms::LedgerReadStatus::kNotFound) {
        last_error = read.message;
        std::this_thread::sleep_for(10ms);
        found = 0;
        break;
      }
    }
    if (found == keys.size()) {
      return true;
    }
    if (found != 0) {
      *error = "OMS 账本只存在部分初始记录";
      return false;
    }
    if (!transaction.Put(
            keys[0], oms::EncodeAccountBalance({
                         .available_cash = kBuyerInitialCash,
                         .frozen_cash = 0,
                         .version = 0,
                     })) ||
        !transaction.Put(
            keys[1], oms::EncodeAccountBalance({
                         .available_cash = 0,
                         .frozen_cash = 0,
                         .version = 0,
                     })) ||
        !transaction.Put(
            keys[2], oms::EncodePosition({
                         .available_qty = 0,
                         .frozen_qty = 0,
                         .avg_cost = 0,
                     })) ||
        !transaction.Put(
            keys[3], oms::EncodePosition({
                         .available_qty = seller_qty,
                         .frozen_qty = 0,
                         .avg_cost = price,
                     }))) {
      *error = "初始化 OMS 账本写缓冲失败";
      return false;
    }
    switch (transaction.Commit()) {
      case oms::LedgerTransaction::CommitStatus::kCommitted:
        return true;
      case oms::LedgerTransaction::CommitStatus::kRetryable:
        last_error = "初始化事务提交可重试";
        std::this_thread::sleep_for(10ms);
        break;
      case oms::LedgerTransaction::CommitStatus::kStorageError:
        *error = "初始化 OMS 账本提交失败";
        return false;
    }
  }
  *error = "初始化 OMS 账本重试耗尽: " + last_error;
  return false;
}

tradebridge::AuditAccountSnapshot InitialAccount(
    trading::AccountId account_id, std::int64_t cash,
    trading::SymbolId symbol_id, trading::Qty qty) {
  return {
      .account_id = account_id,
      .available_cash = cash,
      .frozen_cash = 0,
      .positions =
          {
              {symbol_id, {.available_qty = qty, .frozen_qty = 0}},
          },
  };
}

oms::OrderSubmitRequest NewOrder(
    std::uint64_t req_id, trading::AccountId account_id,
    trading::Side side, trading::OrderType order_type,
    trading::Price price, trading::SymbolId symbol_id,
    std::uint64_t timestamp_ns) {
  return {
      .client_order_id = "cluster-" + std::to_string(req_id),
      .command =
          trading::OrderCommand{
              .req_id = req_id,
              .cmd_type = trading::CmdType::kNewOrder,
              .side = side,
              .order_type = order_type,
              .symbol_id = symbol_id,
              .order_id = 0,
              .account_id = account_id,
              .price = order_type == trading::OrderType::kMarket
                           ? 0
                           : price,
              .qty = 1,
              .timestamp_ns = timestamp_ns,
          },
  };
}

bool WaitForEmptyAsks(tradebridge::TradingRuntime& runtime,
                      trading::SymbolId symbol_id) {
  const auto deadline = std::chrono::steady_clock::now() + 30s;
  while (std::chrono::steady_clock::now() < deadline) {
    const std::optional<feedhub::L2Snapshot> snapshot =
        runtime.GetL2Snapshot(symbol_id);
    if (snapshot.has_value() && snapshot->ask_count == 0) {
      return true;
    }
    std::this_thread::yield();
  }
  return false;
}

bool WriteResult(const Options& options,
                 const tradebridge::RecoveryResult& recovery,
                 const Summary& summary) {
  std::error_code error;
  if (!options.result_file.parent_path().empty()) {
    std::filesystem::create_directories(
        options.result_file.parent_path(), error);
    if (error) {
      std::cerr << "无法创建结果目录: " << error.message() << '\n';
      return false;
    }
  }
  std::ofstream output(options.result_file);
  if (!output) {
    std::cerr << "无法写入结果文件: " << options.result_file << '\n';
    return false;
  }
  output << "{\n"
         << "  \"feature\": \""
         << (options.chaos_mode ? "F3.3" : "F3.2") << "\",\n"
         << "  \"orders_submitted\": " << summary.orders_submitted
         << ",\n"
         << "  \"orders_accepted\": " << summary.orders_accepted
         << ",\n"
         << "  \"resumed_order_count\": "
         << summary.resumed_order_count << ",\n"
         << "  \"trade_count\": " << summary.trade_count << ",\n"
         << "  \"recovered_trade_qty\": "
         << summary.recovered_trade_qty << ",\n"
         << "  \"accounts_loaded\": " << recovery.accounts_loaded
         << ",\n"
         << "  \"symbols_recovered\": " << recovery.symbols_recovered
         << ",\n"
         << "  \"risk_decisions\": " << summary.stats.risk_decisions
         << ",\n"
         << "  \"oms_reports\": " << summary.stats.oms_reports << ",\n"
         << "  \"oms_dispatch_failures\": "
         << summary.stats.oms_dispatch_failures << ",\n"
         << "  \"feed_frames\": " << summary.stats.feed_frames << ",\n"
         << "  \"feed_trades\": " << summary.stats.feed_trades << ",\n"
         << "  \"feed_gaps\": " << summary.stats.feed_gaps << ",\n"
         << "  \"feed_overruns\": " << summary.stats.feed_overruns
         << ",\n"
         << "  \"match_journals\": " << summary.match_journal_count
         << ",\n"
         << "  \"match_snapshots\": "
         << summary.match_snapshot_count << ",\n"
         << "  \"match_persistence_failed\": "
         << (summary.match_persistence_failed ? "true" : "false")
         << ",\n"
         << "  \"last_feed_seq_num\": "
         << summary.stats.last_feed_seq_num << ",\n"
         << "  \"inv_1_cash\": "
         << (summary.audit.cash_conservation.passed ? "true" : "false")
         << ",\n"
         << "  \"inv_2_position\": "
         << (summary.audit.position_conservation.passed ? "true"
                                                        : "false")
         << ",\n"
         << "  \"inv_3_l2\": "
         << (summary.audit.l2_mirror.passed ? "true" : "false")
         << ",\n"
         << "  \"inv_4_volume\": "
         << (summary.audit.trade_volume.passed ? "true" : "false")
         << ",\n"
         << "  \"eod_ok\": "
         << (summary.eod_ok ? "true" : "false") << ",\n"
         << "  \"eod_trade_count\": " << summary.eod_trade_count
         << ",\n"
         << "  \"result\": \""
         << (summary.audit.ok() &&
                     (!options.chaos_mode || summary.eod_ok)
                 ? "PASS"
                 : "FAIL")
         << "\"\n"
         << "}\n";
  return static_cast<bool>(output);
}

bool Run(const Options& options, Summary* summary,
         tradebridge::RecoveryResult* recovery_output,
         std::string* error) {
  tradebridge::AShareReplayOptions replay_options{
      .database_path = options.database_path,
      .start_date = options.start_date,
      .end_date = options.end_date,
      .instruments =
          {
              {
                  .stock_code = options.stock_code,
                  .symbol_id = options.symbol_id,
                  .limit_rate = std::nullopt,
              },
          },
  };
  tradebridge::AShareReplayDriver replay(replay_options);
  if (!replay.Load() || replay.bars().empty()) {
    *error = "加载 DuckDB 日线失败: " + replay.error();
    return false;
  }
  riskgate::RiskConfig risk_config = replay.BuildRiskConfig();
  if (!risk_config.IsValid() || risk_config.symbol_limits.empty()) {
    *error = "A 股风控配置无效";
    return false;
  }
  risk_config.max_order_qty = 1'000'000;
  risk_config.max_order_notional =
      std::numeric_limits<std::int64_t>::max();
  risk_config.max_orders_per_sec = 1'000'000;
  risk_config.max_cancels_per_sec = 1'000'000;
  const trading::Price trade_price = replay.bars().front().close;
  const trading::Qty seller_qty =
      static_cast<trading::Qty>(options.order_count / 2);

  PdRangeReserver reserver(options.pd_endpoints);
  if (options.chaos_mode) {
    std::uint64_t first_id = 0;
    const raftkv::Status status =
        reserver.Reserve(1, &first_id);
    if (!status.ok() || first_id == 0) {
      *error = "RaftPD Leader 探活失败: " + status.ToString();
      return false;
    }
  }
  std::unique_ptr<oms::LedgerTransactionFactory> ledger_factory;
  if (options.chaos_mode) {
    oms::RaftProxyTransactionOptions transaction_options;
    transaction_options.pd_endpoint = reserver.LeaderEndpoint();
    transaction_options.rpc_timeout_ms = 2'000;
    transaction_options.max_attempts = 100;
    transaction_options.initial_backoff_ms = 10;
    transaction_options.max_backoff_ms = 500;
    transaction_options.lock_ttl_ms = 3'000;
    ledger_factory =
        oms::CreateRaftProxyTransactionFactory(
            std::move(transaction_options));
  } else {
    ledger_factory = std::make_unique<MemoryLedgerFactory>();
  }
  SerializedLedgerFactory ledger(std::move(ledger_factory));
  if (!options.chaos_stage2 &&
      !SeedLedger(ledger, options.symbol_id, trade_price,
                  seller_qty, error)) {
    return false;
  }
  raftpd::IdAllocator order_ids(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      256);
  raftpd::IdAllocator trade_ids_source(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      256);
  RaftTradeIdAllocator trade_ids(trade_ids_source);
  PersistentConfigClient config_client(ledger);
  PersistentIdempotencyStore idempotency_store(ledger);
  ZeroFeeProvider fees;
  PersistentWorkingStore working_store(ledger);
  PersistentReportSink report_sink(ledger);
  std::unique_ptr<LedgerSnapshotKvClient> snapshot_client;
  std::unique_ptr<matchcore::KvSnapshotStore> snapshot_store;
  std::unique_ptr<matchcore::SnapshotBackend> snapshot_backend;
  if (options.chaos_mode) {
    snapshot_client =
        std::make_unique<LedgerSnapshotKvClient>(ledger);
    snapshot_store =
        std::make_unique<matchcore::KvSnapshotStore>(
            *snapshot_client);
    snapshot_backend = std::move(snapshot_store);
  } else {
    snapshot_backend = std::make_unique<EmptySnapshotBackend>();
  }
  tradebridge::TradingRuntimeOptions runtime_options;
  runtime_options.match_snapshot_backend =
      options.chaos_mode ? snapshot_backend.get() : nullptr;
  runtime_options.match_snapshot_interval =
      options.chaos_mode ? options.snapshot_interval : 0;
  tradebridge::TradingRuntime runtime(
      config_client, risk_config, idempotency_store, order_ids,
      fees, working_store, report_sink, trade_ids,
      std::move(runtime_options));
  tradebridge::RecoveryOrchestrator recovery(
      runtime, order_ids, trade_ids, ledger, *snapshot_backend,
      {
          .raft_pd =
              [&reserver] {
                std::uint64_t first_id = 0;
                return reserver.Reserve(1, &first_id).ok();
              },
          .kv_store =
              [&options] {
                return TcpReady(options.kv_host, options.kv_port);
              },
          .raft_proxy =
              [&options] {
                return TcpReady(options.proxy_host, options.proxy_port);
              },
      });
  const std::vector<trading::SymbolId> symbols = {options.symbol_id};
  tradebridge::RecoveryResult recovery_result =
      recovery.Recover(symbols);
  *recovery_output = recovery_result;
  if (!recovery_result.ok()) {
    *error = "启动恢复失败: " + recovery_result.message;
    return false;
  }
  std::string recovered_ledger_error;
  const std::optional<tradebridge::OmsLedgerAuditSnapshot>
      recovered_ledger =
          tradebridge::SystemInvariantAuditor::CaptureLedger(
              ledger, &recovered_ledger_error);
  if (!recovered_ledger.has_value()) {
    *error = "无法读取恢复前账本: " + recovered_ledger_error;
    runtime.Shutdown();
    return false;
  }
  for (const auto& [symbol_id, qty] :
       recovered_ledger->trade_qty) {
    if (symbol_id == options.symbol_id) {
      summary->recovered_trade_qty += qty;
    }
  }
  const std::uint64_t timestamp_base =
      static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::sys_days{
                  replay.bars().front().trade_date}
                  .time_since_epoch())
              .count());
  const std::size_t begin_order =
      options.chaos_mode ? options.order_start : 0;
  const std::size_t end_order =
      options.chaos_mode && !options.chaos_stage2
          ? options.stage1_end
          : options.order_count;
  std::uint64_t req_id = begin_order + 1;
  bool leader_fault_marked = false;
  std::size_t accepted_orders = begin_order;
  for (std::size_t pair = begin_order / 2;
       pair < end_order / 2; ++pair) {
    const std::size_t submitted_orders = pair * 2;
    if (options.chaos_mode && !options.chaos_stage2 &&
        !leader_fault_marked &&
        submitted_orders >= options.leader_fault_order) {
      if (!WriteMarker(
              options.leader_fault_ready,
              "leader-fault-ready\n")) {
        *error = "无法写入 Leader 故障屏障";
        runtime.Shutdown();
        return false;
      }
      leader_fault_marked = true;
      if (!WaitForMarker(options.leader_fault_done, 120s)) {
        *error = "等待 RaftKV 新 Leader 超时";
        runtime.Shutdown();
        return false;
      }
    }
    const std::uint64_t sell_req_id = req_id++;
    oms::OrderPipelineResult sell = runtime.Submit(NewOrder(
        sell_req_id, kSellerAccount, trading::Side::kSell,
        trading::OrderType::kLimit, trade_price, options.symbol_id,
        timestamp_base + sell_req_id)).get();
    if (sell.status != oms::OrderPipelineStatus::kAccepted) {
      *error = "卖单被拒绝: " + std::string(StatusName(sell.status)) +
               " (pair=" + std::to_string(pair) + ")";
      if (sell.status == oms::OrderPipelineStatus::kStoreError) {
        *error += " " + working_store.Error();
      } else if (sell.status ==
                 oms::OrderPipelineStatus::kIdempotencyError) {
        *error += " idem=" + idempotency_store.Error() +
                  " alloc=" + reserver.Error();
      }
      runtime.Shutdown();
      return false;
    }
    ++accepted_orders;
    const std::uint64_t buy_req_id = req_id++;
    oms::OrderPipelineResult buy = runtime.Submit(NewOrder(
        buy_req_id, kBuyerAccount, trading::Side::kBuy,
        trading::OrderType::kMarket, 0, options.symbol_id,
        timestamp_base + buy_req_id)).get();
    if (buy.status != oms::OrderPipelineStatus::kAccepted) {
      *error = "买单被拒绝: " + std::string(StatusName(buy.status)) +
               " (pair=" + std::to_string(pair) + ")";
      if (buy.status == oms::OrderPipelineStatus::kStoreError) {
        *error += " " + working_store.Error();
      } else if (buy.status ==
                 oms::OrderPipelineStatus::kIdempotencyError) {
        *error += " idem=" + idempotency_store.Error() +
                  " alloc=" + reserver.Error();
      }
      runtime.Shutdown();
      return false;
    }
    ++accepted_orders;
    if ((pair + 1) % kBatchPairs == 0 &&
        !WaitForEmptyAsks(runtime, options.symbol_id)) {
      *error = "撮合队列未在批次边界排空";
      runtime.Shutdown();
      return false;
    }
  }
  if (!WaitForEmptyAsks(runtime, options.symbol_id)) {
    *error = "终态卖盘未排空";
    runtime.Shutdown();
    return false;
  }
  if (options.chaos_mode && !options.chaos_stage2) {
    if (!leader_fault_marked) {
      *error = "Stage 1 未触发 Leader 故障屏障";
      runtime.Shutdown();
      return false;
    }
    const auto persistence_deadline =
        std::chrono::steady_clock::now() + 300s;
    while (std::chrono::steady_clock::now() <
           persistence_deadline) {
      const tradebridge::TradingRuntimeStats stats =
          runtime.Stats();
      if (stats.match_persistence_failed) {
        *error = "撮合快照或 WAL 持久化失败";
        runtime.Shutdown();
        return false;
      }
      const std::uint64_t expected_reports =
          accepted_orders + accepted_orders / 2;
      if (stats.match_journals >= accepted_orders &&
          stats.match_snapshots >= 2 &&
          stats.oms_reports >= expected_reports &&
          stats.oms_dispatch_failures == 0) {
        std::string ledger_error;
        const std::optional<tradebridge::OmsLedgerAuditSnapshot>
            crash_ledger =
                tradebridge::SystemInvariantAuditor::CaptureLedger(
                    ledger, &ledger_error);
        if (!crash_ledger.has_value()) {
          *error = "进程故障前账本不可读: " + ledger_error;
          runtime.Shutdown();
          return false;
        }
        trading::Qty settled_qty = 0;
        for (const auto& [symbol_id, qty] :
             crash_ledger->trade_qty) {
          if (symbol_id == options.symbol_id) {
            settled_qty += qty;
          }
        }
        if (settled_qty <
            static_cast<trading::Qty>(accepted_orders / 2)) {
          std::this_thread::sleep_for(20ms);
          continue;
        }
        const std::string marker =
            "process-crash-ready journals=" +
            std::to_string(stats.match_journals) +
            " snapshots=" +
            std::to_string(stats.match_snapshots) +
            " settled_qty=" + std::to_string(settled_qty) + "\n";
        if (!WriteMarker(options.process_crash_ready, marker)) {
          *error = "无法写入进程故障屏障";
          runtime.Shutdown();
          return false;
        }
        std::cout << "chaos stage 1 ready for SIGKILL"
                  << " journals=" << stats.match_journals
                  << " snapshots=" << stats.match_snapshots << '\n';
        while (true) {
          std::this_thread::sleep_for(1s);
        }
      }
      std::this_thread::sleep_for(20ms);
    }
    *error = "撮合持久化未在期限内排空";
    runtime.Shutdown();
    return false;
  }
  runtime.Shutdown();

  std::optional<tradebridge::TradingRuntimeAuditSnapshot>
      runtime_snapshot = runtime.CaptureAuditSnapshot();
  if (!runtime_snapshot.has_value()) {
    *error = "无法采集 Runtime 审计快照";
    return false;
  }
  if (options.chaos_stage2) {
    for (const auto& [symbol_id, qty] :
         recovered_ledger->trade_qty) {
      runtime_snapshot->feedhub_trade_qty[symbol_id] += qty;
      runtime_snapshot->matchcore_trade_qty[symbol_id] += qty;
    }
  }
  std::string ledger_error;
  const std::optional<tradebridge::OmsLedgerAuditSnapshot>
      ledger_snapshot =
          tradebridge::SystemInvariantAuditor::CaptureLedger(
              ledger, &ledger_error);
  if (!ledger_snapshot.has_value()) {
    *error = "无法采集 OMS 审计快照: " + ledger_error;
    return false;
  }
  const tradebridge::SystemAuditInput audit_input{
      .initial_accounts =
          {
              InitialAccount(kBuyerAccount, kBuyerInitialCash,
                             options.symbol_id, 0),
              InitialAccount(kSellerAccount, 0, options.symbol_id,
                             seller_qty),
          },
      .runtime = *runtime_snapshot,
      .ledger = *ledger_snapshot,
  };
  summary->accounts_loaded = recovery_result.accounts_loaded;
  summary->orders_submitted = options.order_count;
  summary->orders_accepted = accepted_orders;
  summary->resumed_order_count = begin_order;
  summary->stats = runtime.Stats();
  summary->match_journal_count = summary->stats.match_journals;
  summary->match_snapshot_count = summary->stats.match_snapshots;
  summary->match_persistence_failed =
      summary->stats.match_persistence_failed;
  for (const auto& [symbol_id, qty] :
       ledger_snapshot->trade_qty) {
    if (symbol_id == options.symbol_id) {
      summary->trade_count +=
          static_cast<std::size_t>(qty);
    }
  }
  summary->last_feed_seq_num = summary->stats.last_feed_seq_num;
  summary->audit =
      tradebridge::SystemInvariantAuditor::Audit(audit_input);
  if (!summary->audit.ok()) {
    *error = "系统不变量审计失败";
    if (!summary->audit.cash_conservation.passed) {
      *error += " INV-1=" + summary->audit.cash_conservation.detail;
    }
    if (!summary->audit.position_conservation.passed) {
      *error += " INV-2=" + summary->audit.position_conservation.detail;
    }
    if (!summary->audit.l2_mirror.passed) {
      *error += " INV-3=" + summary->audit.l2_mirror.detail;
    }
    if (!summary->audit.trade_volume.passed) {
      *error += " INV-4=" + summary->audit.trade_volume.detail;
    }
    static_cast<void>(WriteResult(options, *recovery_output, *summary));
    return false;
  }
  if (options.chaos_stage2) {
    oms::EodReconciler reconciler(
        ledger,
        {
            .max_attempts = 800,
            .retry_delay = std::chrono::milliseconds(50),
            .schedule_interval = std::chrono::hours{24},
            .date_provider = {},
        });
    const oms::EodResult eod = reconciler.Reconcile(
        DateText(replay.bars().front().trade_date));
    summary->eod_ok = eod.ok();
    summary->eod_trade_count = eod.report.trade_count;
    if (!summary->eod_ok) {
      *error = "日终对账失败: " + eod.message;
      static_cast<void>(
          WriteResult(options, *recovery_output, *summary));
      return false;
    }
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Options options;
  if (!ParseOptions(argc, argv, &options)) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
      return 0;
    }
    return 2;
  }
  if (options.probe_pd) {
    try {
      PdRangeReserver reserver(options.pd_endpoints);
      std::uint64_t first_id = 0;
      const raftkv::Status status = reserver.Reserve(1, &first_id);
      if (!status.ok() || first_id == 0) {
        std::cerr << status.ToString() << '\n';
        return 1;
      }
      std::cout << reserver.LeaderEndpoint() << '\n';
      return 0;
    } catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  try {
    Summary summary;
    tradebridge::RecoveryResult recovery;
    std::string error;
    if (!Run(options, &summary, &recovery, &error)) {
      std::cerr << "TradeBridge "
                << (options.chaos_mode ? "F3.3" : "F3.2")
                << " 失败: " << error << '\n';
      return 1;
    }
    if (!WriteResult(options, recovery, summary)) {
      return 1;
    }
    std::cout << "TradeBridge "
              << (options.chaos_mode ? "F3.3" : "F3.2")
              << " PASS"
              << " orders=" << summary.orders_submitted
              << " trades=" << summary.trade_count
              << " accounts=" << summary.accounts_loaded
              << " feed_seq=" << summary.last_feed_seq_num
              << " result=" << options.result_file << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "TradeBridge "
              << (options.chaos_mode ? "F3.3" : "F3.2")
              << " 异常: " << error.what() << '\n';
    return 1;
  }
}
