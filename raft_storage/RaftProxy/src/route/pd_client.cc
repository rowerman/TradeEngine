#include "raftproxy/route/pd_client.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <coroutine>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "pd.pb.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/rpc_client.h"
#include "raftpd/common/pd_methods.h"
#include "raftproxy/coro/executor.h"
#include "raftproxy/storage_client/rpc_awaiter.h"

namespace raftproxy {
namespace {

constexpr uint64_t kTsoLogicalBits = 18;
constexpr uint64_t kTsoLogicalSpace = 1ULL << kTsoLogicalBits;
constexpr uint64_t kTsoMaxPhysical = (1ULL << 46) - 1;

struct Endpoint {
  std::string host;
  uint16_t port = 0;
};

std::optional<Endpoint> ParseEndpoint(std::string_view value) {
  const std::size_t separator = value.rfind(':');
  if (separator == std::string_view::npos || separator == 0 ||
      separator + 1 == value.size()) {
    return std::nullopt;
  }

  uint32_t port = 0;
  const std::string_view port_text = value.substr(separator + 1);
  const auto [end, error] = std::from_chars(
      port_text.data(), port_text.data() + port_text.size(), port);
  if (error != std::errc{} ||
      end != port_text.data() + port_text.size() ||
      port == 0 || port > 65535) {
    return std::nullopt;
  }
  return Endpoint{std::string(value.substr(0, separator)),
                  static_cast<uint16_t>(port)};
}

raftkv::Status ParsePdError(std::string_view error) {
  const std::size_t separator = error.find(':');
  const std::string_view code = error.substr(0, separator);
  if (code == "NotFound") {
    return raftkv::Status::NotFound(std::string(error));
  }
  if (code == "NotLeader") {
    return raftkv::Status::NotLeader(std::string(error));
  }
  if (code == "Timeout") {
    return raftkv::Status::Timeout(std::string(error));
  }
  if (code == "InvalidArgument") {
    return raftkv::Status::InvalidArgument(std::string(error));
  }
  if (code == "Corruption") {
    return raftkv::Status::Corruption(std::string(error));
  }
  if (code == "IOError") {
    return raftkv::Status::IOError(std::string(error));
  }
  return raftkv::Status::IOError(std::string(error));
}

// 在 EventLoop 线程复用各 PD endpoint 的长连接。
class PdRpcChannel {
 public:
  PdRpcChannel(raftkv::EventLoop* loop,
               uint64_t timeout_ms,
               uint64_t retry_interval_ms,
               uint32_t max_attempts)
      : loop_(loop),
        timeout_ms_(timeout_ms),
        retry_interval_ms_(retry_interval_ms),
        max_attempts_(max_attempts) {}

  raftkv::Status AddEndpoint(std::string_view endpoint) {
    const std::optional<Endpoint> parsed = ParseEndpoint(endpoint);
    if (!parsed.has_value()) {
      return raftkv::Status::InvalidArgument(
          "PD endpoint 格式无效");
    }

    const std::string key(endpoint);
    auto iterator = clients_.find(key);
    if (iterator == clients_.end()) {
      auto client = std::make_unique<raftkv::RpcClient>(
          loop_, "raftproxy-pd-" + key, parsed->host, parsed->port);
      client->Connect();
      iterator = clients_.emplace(key, std::move(client)).first;
      endpoints_.push_back(key);
      if (current_ == nullptr) {
        current_index_ = endpoints_.size() - 1;
        current_ = iterator->second.get();
      }
    }
    return raftkv::Status::OK();
  }

  raftkv::Status SwitchEndpoint(std::string_view endpoint) {
    const raftkv::Status status = AddEndpoint(endpoint);
    if (!status.ok()) {
      return status;
    }
    const std::string key(endpoint);
    for (std::size_t index = 0; index < endpoints_.size(); ++index) {
      if (endpoints_[index] == key) {
        current_index_ = index;
        current_ = clients_.at(key).get();
        return raftkv::Status::OK();
      }
    }
    return raftkv::Status::Corruption(
        "PD endpoint 索引丢失");
  }

  bool SelectConnected() {
    if (endpoints_.empty()) {
      return false;
    }
    for (std::size_t offset = 0; offset < endpoints_.size(); ++offset) {
      const std::size_t index =
          (current_index_ + offset) % endpoints_.size();
      raftkv::RpcClient* candidate =
          clients_.at(endpoints_[index]).get();
      if (candidate->Connected()) {
        current_index_ = index;
        current_ = candidate;
        return true;
      }
    }
    return false;
  }

  void RotateEndpoint() {
    if (endpoints_.size() <= 1) {
      return;
    }
    current_index_ = (current_index_ + 1) % endpoints_.size();
    current_ = clients_.at(endpoints_[current_index_]).get();
  }

  bool Connected() const {
    return current_ != nullptr && current_->Connected();
  }

  std::size_t EndpointCount() const { return endpoints_.size(); }
  raftkv::RpcClient* client() const { return current_; }
  raftkv::EventLoop* loop() const { return loop_; }
  uint64_t timeout_ms() const { return timeout_ms_; }
  uint64_t retry_interval_ms() const { return retry_interval_ms_; }
  uint32_t max_attempts() const { return max_attempts_; }

 private:
  raftkv::EventLoop* loop_;
  uint64_t timeout_ms_;
  uint64_t retry_interval_ms_;
  uint32_t max_attempts_;
  std::unordered_map<std::string,
                     std::unique_ptr<raftkv::RpcClient>>
      clients_;
  std::vector<std::string> endpoints_;
  std::size_t current_index_ = 0;
  raftkv::RpcClient* current_ = nullptr;
};

void ValidateOptions(const raftkv::EventLoop* loop,
                     const PdClientOptions& options) {
  if (loop == nullptr) {
    throw std::invalid_argument("PD EventLoop 不能为空");
  }
  if (!options.endpoint.empty() && !options.endpoints.empty()) {
    throw std::invalid_argument(
        "PD endpoint 与 endpoints 不能同时设置");
  }
  if (options.endpoint.empty() && options.endpoints.empty()) {
    throw std::invalid_argument("PD endpoint 不能为空");
  }
  if (options.rpc_timeout_ms == 0 ||
      options.retry_interval_ms == 0 ||
      options.max_attempts == 0) {
    throw std::invalid_argument("PD 重试配置必须为正数");
  }
}

std::vector<std::string> CandidateEndpoints(
    const PdClientOptions& options) {
  std::vector<std::string> candidates = options.endpoints;
  if (!options.endpoint.empty()) {
    candidates.push_back(options.endpoint);
  }
  std::unordered_set<std::string> unique;
  for (const std::string& endpoint : candidates) {
    if (!ParseEndpoint(endpoint).has_value()) {
      throw std::invalid_argument(
          "PD endpoint 格式无效: " + endpoint);
    }
    if (!unique.insert(endpoint).second) {
      throw std::invalid_argument(
          "PD endpoint 重复: " + endpoint);
    }
  }
  if (candidates.empty()) {
    throw std::invalid_argument("PD endpoint 不能为空");
  }
  return candidates;
}

bool IsRetryableTransport(const raftkv::Status& status) {
  return status.code() == raftkv::Code::kTimeout ||
         status.code() == raftkv::Code::kIOError;
}

}  // namespace

class PdClient::Impl {
 public:
  Impl(raftkv::EventLoop* loop, PdClientOptions options)
      : channel_(loop, options.rpc_timeout_ms,
                 options.retry_interval_ms,
                 options.max_attempts),
        max_redirects_(options.max_redirects) {
    ValidateOptions(loop, options);
    for (const std::string& endpoint :
         CandidateEndpoints(options)) {
      const raftkv::Status status =
          channel_.AddEndpoint(endpoint);
      if (!status.ok()) {
        throw std::invalid_argument(status.ToString());
      }
    }
  }

  Task<StatusOr<RegionRoute>> GetRegionByKey(
      std::string_view key) {
    uint32_t redirects = 0;
    for (uint32_t attempt = 0; attempt < channel_.max_attempts();
         ++attempt) {
      if (!channel_.SelectConnected()) {
        channel_.RotateEndpoint();
        co_await AsyncSleep(channel_.loop(),
                            channel_.retry_interval_ms());
        continue;
      }

      raftpd::proto::GetRegionRequest request;
      request.set_key(key.data(), key.size());
      StatusOr<raftpd::proto::GetRegionResponse> result =
          co_await CoCall<raftpd::proto::GetRegionResponse>(
              channel_.client(), raftpd::kPdGetRegionRpcMethod,
              request, channel_.timeout_ms());
      if (!result.ok()) {
        if (IsRetryableTransport(result.status()) &&
            channel_.EndpointCount() > 1) {
          channel_.RotateEndpoint();
          continue;
        }
        co_return result.status();
      }

      // 控制面响应转为独立快照，避免嵌套 Region 跨异步返回链共享生命周期。
      raftpd::proto::GetRegionResponse response;
      response.CopyFrom(result.value());
      if (!response.error().empty()) {
        const raftkv::Status error = ParsePdError(response.error());
        if (error.code() != raftkv::Code::kNotLeader) {
          co_return error;
        }
        if (!response.leader_hint().empty() &&
            redirects < max_redirects_) {
          const raftkv::Status switch_status =
              channel_.SwitchEndpoint(response.leader_hint());
          if (!switch_status.ok()) {
            co_return switch_status;
          }
          ++redirects;
          continue;
        }
        if (channel_.EndpointCount() > 1) {
          channel_.RotateEndpoint();
          continue;
        }
        co_return error;
      }

      if (!response.has_region() ||
          !response.has_leader() ||
          !response.has_leader_store() ||
          response.region().id() == 0 ||
          response.leader().id() == 0 ||
          response.leader().store_id() == 0 ||
          response.leader_store().id() == 0 ||
          response.leader_store().address().empty()) {
        co_return raftkv::Status::Corruption(
            "PD Region 响应字段不完整");
      }

      RegionRoute route;
      route.region_id = response.region().id();
      route.start_key = response.region().start_key();
      route.end_key = response.region().end_key();
      route.epoch_conf_ver = response.region().epoch().conf_ver();
      route.epoch_version = response.region().epoch().version();
      route.leader_peer_id = response.leader().id();
      route.leader_store_id = response.leader_store().id();
      route.leader_address = response.leader_store().address();
      co_return route;
    }
    co_return raftkv::Status::Timeout(
        "PD Region 查询连接或重试超限");
  }

 private:
  PdRpcChannel channel_;
  uint32_t max_redirects_;
};

class TsoClient::Impl
    : public std::enable_shared_from_this<TsoClient::Impl> {
 public:
  Impl(raftkv::EventLoop* loop, PdClientOptions options)
      : channel_(loop, options.rpc_timeout_ms,
                 options.retry_interval_ms,
                 options.max_attempts),
        max_redirects_(options.max_redirects) {
    ValidateOptions(loop, options);
    for (const std::string& endpoint :
         CandidateEndpoints(options)) {
      const raftkv::Status status =
          channel_.AddEndpoint(endpoint);
      if (!status.ok()) {
        throw std::invalid_argument(status.ToString());
      }
    }
  }

  Task<StatusOr<uint64_t>> GetTimestamp() {
    const auto start = std::chrono::steady_clock::now();
    StatusOr<uint64_t> result = co_await GetTimestampOnce();
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start);
    if (result.ok()) {
      const uint64_t latency_us =
          elapsed.count() > 0
              ? static_cast<uint64_t>(elapsed.count())
              : 0;
      const auto now_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch());
      // 同一把锁内更新缓存与成功计数，保证快照 valid/successes 一致。
      std::lock_guard<std::mutex> lock(snapshot_mutex_);
      snapshot_valid_ = true;
      last_tso_ = result.value();
      last_latency_us_ = latency_us;
      updated_at_unix_ms_ =
          now_ms.count() > 0 ? static_cast<uint64_t>(now_ms.count()) : 0;
      ++fetch_successes_;
    } else {
      std::lock_guard<std::mutex> lock(snapshot_mutex_);
      ++fetch_failures_;
    }
    co_return result;
  }

  TsoSnapshot GetCachedTsoSnapshot() const {
    TsoSnapshot snapshot;
    // 锁内读取全部字段，提供一致的多字段快照。
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    snapshot.valid = snapshot_valid_;
    snapshot.last_tso = last_tso_;
    snapshot.last_latency_us = last_latency_us_;
    snapshot.updated_at_unix_ms = updated_at_unix_ms_;
    snapshot.fetch_successes = fetch_successes_;
    snapshot.fetch_failures = fetch_failures_;
    return snapshot;
  }

  void StartBackgroundRefresh(uint64_t interval_ms) {
    if (interval_ms == 0) {
      throw std::invalid_argument("TSO 后台刷新间隔不能为 0");
    }
    std::lock_guard<std::mutex> lock(background_mutex_);
    if (background_state_ != nullptr &&
        background_state_->active.load(std::memory_order_acquire)) {
      return;
    }
    auto state = std::make_shared<BackgroundState>();
    state->interval_ms = interval_ms;
    // 先成功排期再发布状态，避免回调观察到半初始化代际或异常后卡死。
    ScheduleBackgroundTimerLocked(state, 0);
    if (!state->timer_scheduled) {
      throw std::runtime_error("TSO 后台刷新定时器创建失败");
    }
    background_state_ = state;
  }

  void StopBackgroundRefresh() {
    std::shared_ptr<BackgroundState> state;
    raftkv::TimerId timer_id = 0;
    bool cancel_timer = false;
    {
      std::lock_guard<std::mutex> lock(background_mutex_);
      state = std::move(background_state_);
      if (state != nullptr) {
        state->active.store(false, std::memory_order_release);
        if (state->timer_scheduled) {
          timer_id = state->timer_id;
          cancel_timer = timer_id != 0;
          state->timer_scheduled = false;
          state->timer_id = 0;
        }
      }
    }
    // TimerQueue::CancelTimer 线程安全；取消已触发定时器无害。
    if (cancel_timer) {
      (void)channel_.loop()->CancelTimer(timer_id);
    }
  }

  bool HasInFlightBackgroundRefresh() const {
    return in_flight_ticks_.load(std::memory_order_acquire) > 0;
  }

 private:
  // 单次刷新代际状态；除 active 外均由 background_mutex_ 保护。
  struct BackgroundState {
    std::atomic<bool> active{true};
    uint64_t interval_ms = 0;
    raftkv::TimerId timer_id = 0;
    bool timer_scheduled = false;
  };

  // 自毁式 fire-and-forget 协程：首尾均不挂起，结束时帧自动销毁。
  struct DetachedTick {
    struct promise_type {
      DetachedTick get_return_object() noexcept { return {}; }
      std::suspend_never initial_suspend() noexcept { return {}; }
      std::suspend_never final_suspend() noexcept { return {}; }
      void return_void() noexcept {}
      void unhandled_exception() noexcept { std::terminate(); }
    };
  };

  // 预约下一次刷新；空闲等待期间只保存 weak_ptr，不形成引用环。
  void ScheduleBackgroundTimerLocked(
      const std::shared_ptr<BackgroundState>& state,
      uint64_t delay_ms) {
    std::weak_ptr<Impl> weak_self = shared_from_this();
    std::weak_ptr<BackgroundState> weak_state = state;
    state->timer_id = channel_.loop()->RunAfter(
        delay_ms, [weak_self, weak_state] {
          std::shared_ptr<Impl> self = weak_self.lock();
          if (self == nullptr) {
            return;
          }
          std::shared_ptr<BackgroundState> locked_state =
              weak_state.lock();
          if (locked_state == nullptr) {
            return;
          }
          self->OnBackgroundTimer(std::move(self),
                                  std::move(locked_state));
        });
    state->timer_scheduled = state->timer_id != 0;
  }

  void OnBackgroundTimer(std::shared_ptr<Impl> self,
                         std::shared_ptr<BackgroundState> state) {
    {
      std::lock_guard<std::mutex> lock(self->background_mutex_);
      if (!state->active.load(std::memory_order_acquire) ||
          self->background_state_ != state) {
        return;
      }
      state->timer_scheduled = false;
      state->timer_id = 0;
      self->in_flight_ticks_.fetch_add(1, std::memory_order_acq_rel);
    }
    try {
      self->channel_.loop()->QueueInLoop([self, state]() mutable {
        try {
          RunDetachedTick(self, state);
        } catch (...) {
          // 协程帧分配失败，未进入协程体。
          self->CompleteBackgroundTick(state, /*reschedule=*/false);
        }
      });
    } catch (...) {
      self->CompleteBackgroundTick(state, /*reschedule=*/false);
      throw;
    }
  }

  // 单次后台刷新任务；参数按值保存在协程帧中，跨越 co_await 保活。
  static DetachedTick RunDetachedTick(std::shared_ptr<Impl> self,
                                      std::shared_ptr<BackgroundState> state) {
    try {
      // 已停用的代际不再发起 RPC，但仍需完成收尾。
      if (state->active.load(std::memory_order_acquire)) {
        (void)co_await self->GetTimestamp();
      }
    } catch (...) {
      // 单次异常不终止周期刷新，统计由 GetTimestamp 维护。
    }
    self->CompleteBackgroundTick(state, /*reschedule=*/true);
  }

  void CompleteBackgroundTick(const std::shared_ptr<BackgroundState>& state,
                              bool reschedule) noexcept {
    {
      std::lock_guard<std::mutex> lock(background_mutex_);
      if (reschedule && state->active.load(std::memory_order_acquire) &&
          background_state_ == state && !state->timer_scheduled) {
        bool scheduled = false;
        try {
          ScheduleBackgroundTimerLocked(state, state->interval_ms);
          scheduled = state->timer_scheduled;
        } catch (...) {
          state->timer_scheduled = false;
          state->timer_id = 0;
        }
        if (!scheduled) {
          // 排期失败（异常或未拿到定时器）时停用代际，避免永久卡住。
          state->active.store(false, std::memory_order_release);
          if (background_state_ == state) {
            background_state_.reset();
          }
        }
      } else if (!reschedule) {
        state->active.store(false, std::memory_order_release);
        if (background_state_ == state) {
          background_state_.reset();
        }
      }
    }
    in_flight_ticks_.fetch_sub(1, std::memory_order_release);
  }

  Task<StatusOr<uint64_t>> GetTimestampOnce() {
    uint32_t redirects = 0;
    for (uint32_t attempt = 0; attempt < channel_.max_attempts();
         ++attempt) {
      if (!channel_.SelectConnected()) {
        channel_.RotateEndpoint();
        co_await AsyncSleep(channel_.loop(),
                            channel_.retry_interval_ms());
        continue;
      }

      raftpd::proto::TsoRequest request;
      request.set_count(1);
      StatusOr<raftpd::proto::TsoResponse> result =
          co_await CoCall<raftpd::proto::TsoResponse>(
              channel_.client(), raftpd::kPdGetTsoRpcMethod,
              request, channel_.timeout_ms());
      if (!result.ok()) {
        if (IsRetryableTransport(result.status()) &&
            channel_.EndpointCount() > 1) {
          channel_.RotateEndpoint();
          continue;
        }
        co_return result.status();
      }

      const raftpd::proto::TsoResponse& response = result.value();
      if (!response.error().empty()) {
        const raftkv::Status error = ParsePdError(response.error());
        if (error.code() != raftkv::Code::kNotLeader) {
          co_return error;
        }
        if (!response.leader_hint().empty() &&
            redirects < max_redirects_) {
          const raftkv::Status switch_status =
              channel_.SwitchEndpoint(response.leader_hint());
          if (!switch_status.ok()) {
            co_return switch_status;
          }
          ++redirects;
          continue;
        }
        if (channel_.EndpointCount() > 1) {
          channel_.RotateEndpoint();
          continue;
        }
        co_return error;
      }

      if (response.count() != 1 ||
          response.physical_ms() > kTsoMaxPhysical ||
          response.logical() >= kTsoLogicalSpace) {
        co_return raftkv::Status::Corruption(
            "PD TSO 响应字段无效");
      }
      const uint64_t timestamp =
          (response.physical_ms() << kTsoLogicalBits) |
          response.logical();
      co_return timestamp;
    }
    co_return raftkv::Status::Timeout(
        "PD TSO 请求连接或重试超限");
  }

  PdRpcChannel channel_;
  uint32_t max_redirects_;
  mutable std::mutex snapshot_mutex_;
  bool snapshot_valid_ = false;
  uint64_t last_tso_ = 0;
  uint64_t last_latency_us_ = 0;
  uint64_t updated_at_unix_ms_ = 0;
  uint64_t fetch_successes_ = 0;
  uint64_t fetch_failures_ = 0;
  mutable std::mutex background_mutex_;
  std::shared_ptr<BackgroundState> background_state_;
  std::atomic<std::size_t> in_flight_ticks_{0};
};

PdClient::PdClient(raftkv::EventLoop* loop,
                   PdClientOptions options)
    : impl_(std::make_unique<Impl>(loop, std::move(options))) {}

PdClient::~PdClient() = default;

Task<StatusOr<RegionRoute>> PdClient::GetRegionByKey(
    std::string_view key) {
  co_return co_await impl_->GetRegionByKey(key);
}

TsoClient::TsoClient(raftkv::EventLoop* loop,
                     PdClientOptions options)
    : impl_(std::make_shared<Impl>(loop, std::move(options))) {}

TsoClient::~TsoClient() {
  // 先取消后台定时器再释放 Impl；在途 RPC 由协程强引用保活，
  // 调用方须保持 EventLoop 运行至该次刷新完成后再销毁 EventLoop。
  if (impl_ != nullptr) {
    try {
      impl_->StopBackgroundRefresh();
    } catch (...) {
      // 析构函数不能传播 CancelTimer 的异常。
    }
  }
  impl_.reset();
}

Task<StatusOr<uint64_t>> TsoClient::GetTimestamp() {
  co_return co_await impl_->GetTimestamp();
}

TsoSnapshot TsoClient::GetCachedTsoSnapshot() const {
  return impl_->GetCachedTsoSnapshot();
}

void TsoClient::StartBackgroundRefresh(uint64_t interval_ms) {
  impl_->StartBackgroundRefresh(interval_ms);
}

void TsoClient::StopBackgroundRefresh() {
  impl_->StopBackgroundRefresh();
}

bool TsoClient::HasInFlightBackgroundRefresh() const {
  return impl_->HasInFlightBackgroundRefresh();
}

}  // namespace raftproxy
