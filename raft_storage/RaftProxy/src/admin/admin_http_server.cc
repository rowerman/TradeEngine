#include "raftproxy/admin/admin_http_server.h"

#if RAFTPROXY_ENABLE_ADMIN_HTTP

#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/http/http_request.h"
#include "te/net/http/http_response.h"
#include "te/net/http/http_server.h"
#include "te/net/inet_address.h"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace raftproxy {
namespace {

// 在指定 EventLoop 线程同步执行 fn，并等待其完成；保留异常语义。
template <typename Fn>
void RunSyncOnLoop(te::net::EventLoop* loop, Fn&& fn) {
  if (loop == nullptr) {
    throw std::invalid_argument("EventLoop 不能为空");
  }
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  std::exception_ptr error;
  loop->QueueInLoop(
      [&mutex, &cv, &done, &error, fn = std::forward<Fn>(fn)]() mutable {
        try {
          fn();
        } catch (...) {
          error = std::current_exception();
        }
        {
          std::lock_guard<std::mutex> lock(mutex);
          done = true;
          // 持锁通知，避免等待方提前返回并销毁栈上条件变量。
          cv.notify_all();
        }
      });
  std::unique_lock<std::mutex> lock(mutex);
  cv.wait(lock, [&done] { return done; });
  if (error) {
    std::rethrow_exception(error);
  }
}

bool IsSupportedMethod(std::string_view method) {
  return method == "GET" || method == "POST" || method == "HEAD" ||
         method == "PUT" || method == "DELETE";
}

}  // namespace

std::string EscapeJsonString(std::string_view input) {
  std::string output;
  output.reserve(input.size());
  for (unsigned char c : input) {
    switch (c) {
      case '"':
        output += "\\\"";
        break;
      case '\\':
        output += "\\\\";
        break;
      case '\b':
        output += "\\b";
        break;
      case '\f':
        output += "\\f";
        break;
      case '\n':
        output += "\\n";
        break;
      case '\r':
        output += "\\r";
        break;
      case '\t':
        output += "\\t";
        break;
      default:
        if (c < 0x20) {
          static constexpr char kHex[] = "0123456789abcdef";
          output += "\\u00";
          output.push_back(kHex[(c >> 4) & 0x0F]);
          output.push_back(kHex[c & 0x0F]);
        } else {
          output.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return output;
}

class AdminHttpServer::Impl {
 public:
  explicit Impl(AdminHttpServerOptions options) : options_(std::move(options)) {}

  ~Impl() {
    try {
      Stop();
    } catch (...) {
      // 析构路径吞掉异常，避免在 admin 线程上终止进程。
    }
  }

  bool RegisterRoute(std::string path, std::string method,
                     RouteHandler handler) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (state_ != State::kInit) {
      return false;
    }
    if (path.empty() || path.front() != '/' || !IsSupportedMethod(method) ||
        !handler) {
      return false;
    }
    auto [path_it, created] = routes_.try_emplace(std::move(path));
    try {
      return path_it->second.emplace(std::move(method), std::move(handler))
          .second;
    } catch (...) {
      if (created) {
        routes_.erase(path_it);
      }
      throw;
    }
  }

  // 原子批量注册：先完整校验参数与冲突，全部通过后才写入路由表。
  bool RegisterRoutes(std::vector<RouteDefinition> routes) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (state_ != State::kInit) {
      return false;
    }
    std::set<std::pair<std::string_view, std::string_view>> seen;
    for (const RouteDefinition& route : routes) {
      if (route.path.empty() || route.path.front() != '/' ||
          !IsSupportedMethod(route.method) || !route.handler) {
        return false;
      }
      // 同批次内重复 (path, method) 视为冲突。
      if (!seen.emplace(route.path, route.method).second) {
        return false;
      }
      const auto path_it = routes_.find(route.path);
      if (path_it != routes_.end() &&
          path_it->second.find(route.method) != path_it->second.end()) {
        return false;
      }
    }
    // 先在副本上提交，swap 为 noexcept，保证强异常安全。
    auto staged = routes_;
    for (RouteDefinition& route : routes) {
      auto& methods = staged[std::move(route.path)];
      methods.emplace(std::move(route.method), std::move(route.handler));
    }
    routes_.swap(staged);
    return true;
  }

  bool Start(std::string* error_message) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (state_ == State::kRunning) {
      return Fail(error_message, "AdminHttpServer 已启动");
    }
    if (state_ == State::kStopped) {
      return Fail(error_message, "AdminHttpServer 停止后不能重新启动");
    }
    if (options_.listen_ip.empty()) {
      return Fail(error_message, "AdminHttpServer 监听地址不能为空");
    }
    if (options_.io_threads < 0) {
      return Fail(error_message, "AdminHttpServer IO 线程数不能为负");
    }

    try {
      loop_thread_ = std::make_unique<te::net::EventLoopThread>(
          te::net::EventLoopThread::ThreadInitCallback(),
          "raftproxy_admin_loop");
      te::net::EventLoop* loop = loop_thread_->StartLoop();
      if (loop == nullptr) {
        loop_thread_.reset();
        return Fail(error_message, "AdminHttpServer 事件循环线程启动失败");
      }

      bool started = false;
      int saved_errno = 0;
      std::string start_error;
      std::uint16_t bound_port = 0;
      try {
        RunSyncOnLoop(loop, [this, loop, &started, &saved_errno, &start_error,
                             &bound_port] {
          {
            std::lock_guard<std::mutex> id_lock(thread_id_mutex_);
            loop_thread_id_ = std::this_thread::get_id();
          }
          // HttpServer 必须在 admin loop 线程创建与启动。
          auto server = std::make_unique<te::net::HttpServer>(
              loop, te::net::InetAddress(options_.listen_ip, options_.port),
              "raftproxy_admin");
          server->SetThreadNum(options_.io_threads);
          server->SetMaxBodySize(options_.max_body_size);
          server->SetThreadInitCallback([this](te::net::EventLoop*) {
            std::lock_guard<std::mutex> lock(loop_threads_mutex_);
            io_thread_ids_.push_back(std::this_thread::get_id());
          });
          server->SetHttpCallback(
              [this](const te::net::HttpRequest& request,
                     te::net::HttpResponse* response) {
                HandleRequest(request, response);
              });
          if (!server->Start(&saved_errno)) {
            start_error = "AdminHttpServer 监听失败: " +
                          std::string(std::strerror(saved_errno));
            return;
          }
          bound_port = server->LocalAddress().Port();
          http_server_ = std::move(server);
          port_.store(bound_port, std::memory_order_release);
          running_.store(true, std::memory_order_release);
          started = true;
        });
      } catch (const std::exception& error) {
        start_error = std::string("AdminHttpServer 启动失败: ") + error.what();
      }

      if (!started) {
        // 启动失败时安全清理事件循环线程与相关状态。
        running_.store(false, std::memory_order_release);
        port_.store(0, std::memory_order_release);
        // 交由 EventLoopThread 析构函数持锁安全 Quit 并 Join。
        loop_thread_.reset();
        ClearLoopThreadId();
        return Fail(error_message, start_error.empty()
                                        ? "AdminHttpServer 启动失败"
                                        : start_error);
      }

      loop_ = loop;
      state_ = State::kRunning;
      return true;
    } catch (const std::exception& error) {
      running_.store(false, std::memory_order_release);
      port_.store(0, std::memory_order_release);
      loop_thread_.reset();
      ClearLoopThreadId();
      return Fail(error_message,
                  std::string("AdminHttpServer 启动失败: ") + error.what());
    }
  }

  void Stop() {
    EnsureNotAdminLoopThread();

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (state_ == State::kStopped) {
      return;
    }
    if (state_ == State::kInit) {
      // 未启动直接停止：仅标记状态，确保之后不可再启动。
      state_ = State::kStopped;
      return;
    }

    if (loop_ != nullptr) {
      try {
        // 在 admin loop 线程销毁 HttpServer，满足其线程归属约束。
        RunSyncOnLoop(loop_, [this] { http_server_.reset(); });
      } catch (...) {
        // 销毁阶段异常不再向外传播，继续完成线程回收。
      }
    }
    running_.store(false, std::memory_order_release);
    port_.store(0, std::memory_order_release);
    // 交由 EventLoopThread 析构函数持锁安全 Quit 并 Join。
    loop_thread_.reset();
    loop_ = nullptr;
    ClearLoopThreadId();
    state_ = State::kStopped;
  }

  std::uint16_t Port() const {
    return port_.load(std::memory_order_acquire);
  }

  bool IsRunning() const {
    return running_.load(std::memory_order_acquire);
  }

 private:
  enum class State {
    kInit,
    kRunning,
    kStopped,
  };

  static bool Fail(std::string* error_message, std::string message) {
    if (error_message != nullptr) {
      *error_message = std::move(message);
    }
    return false;
  }

  void EnsureNotAdminLoopThread() const {
    const std::thread::id current = std::this_thread::get_id();
    std::thread::id id;
    {
      std::lock_guard<std::mutex> lock(thread_id_mutex_);
      id = loop_thread_id_;
    }
    if (id != std::thread::id{} && current == id) {
      throw std::logic_error(
          "AdminHttpServer::Stop 不能在 admin EventLoop 线程调用");
    }
    {
      std::lock_guard<std::mutex> lock(loop_threads_mutex_);
      for (const auto& io_id : io_thread_ids_) {
        if (io_id != std::thread::id{} && io_id == current) {
          throw std::logic_error(
              "AdminHttpServer::Stop 不能在 admin IO 工作线程调用");
        }
      }
    }
  }

  void ClearLoopThreadId() {
    {
      std::lock_guard<std::mutex> lock(thread_id_mutex_);
      loop_thread_id_ = std::thread::id{};
    }
    {
      std::lock_guard<std::mutex> lock(loop_threads_mutex_);
      io_thread_ids_.clear();
    }
  }

  // io_threads == 0 时在 admin loop 线程处理请求；io_threads > 0 时回调可能
  // 运行在任意 IO worker 线程，先匹配路径，再匹配方法，最后调用 handler。
  void HandleRequest(const te::net::HttpRequest& te_request,
                     te::net::HttpResponse* te_response) {
    AdminHttpRequest request;
    request.method = te_request.MethodString();
    request.path = te_request.Path();
    request.query = te_request.Query();
    request.body = te_request.Body();

    const auto path_it = routes_.find(request.path);
    if (path_it == routes_.end()) {
      SetErrorResponse(te_response, 404, "Not Found", "not found");
      return;
    }

    const auto& method_routes = path_it->second;
    const auto method_it = method_routes.find(request.method);
    if (method_it == method_routes.end()) {
      // std::map 保证方法名已按字典序排列。
      std::string allow;
      for (const auto& entry : method_routes) {
        if (!allow.empty()) {
          allow += ", ";
        }
        allow += entry.first;
      }
      SetErrorResponse(te_response, 405, "Method Not Allowed",
                       "method not allowed");
      te_response->AddHeader("Allow", allow);
      return;
    }

    try {
      AdminHttpResponse response = method_it->second(request);
      ApplyResponse(te_response, std::move(response));
    } catch (...) {
      // handler 异常不能影响 admin 服务继续运行。
      SetErrorResponse(te_response, 500, "Internal Server Error",
                       "internal server error");
    }
  }

  static void SetErrorResponse(te::net::HttpResponse* te_response, int status,
                               const char* status_message,
                               const char* error_code) {
    te_response->SetStatusCode(
        static_cast<te::net::HttpResponse::HttpStatusCode>(status));
    // 含 \r\n\0 的非法值会被 HttpResponse 静默忽略。
    te_response->SetStatusMessage(status_message);
    te_response->SetContentType("application/json; charset=utf-8");
    te_response->SetBody(std::string("{\"error\":\"") + error_code + "\"}");
  }

  static void ApplyResponse(te::net::HttpResponse* te_response,
                            AdminHttpResponse response) {
    if (response.status_code < 100 || response.status_code > 511) {
      response.status_code = 500;
      response.status_message = "Internal Server Error";
    }
    te_response->SetStatusCode(
        static_cast<te::net::HttpResponse::HttpStatusCode>(
            response.status_code));
    // 含 \r\n\0 的非法值会被 HttpResponse 静默忽略。
    if (!response.status_message.empty()) {
      te_response->SetStatusMessage(response.status_message);
    }
    if (!response.content_type.empty()) {
      te_response->SetContentType(response.content_type);
    }
    te_response->SetBody(std::move(response.body));
    for (const auto& entry : response.extra_headers) {
      // 非法头部名或含 \r\n\0 的头部值会被 HttpResponse 静默忽略。
      te_response->AddHeader(entry.first, entry.second);
    }
  }

  AdminHttpServerOptions options_;
  std::map<std::string, std::map<std::string, RouteHandler>> routes_;

  // 串行化生命周期与路由注册。
  std::mutex lifecycle_mutex_;
  State state_ = State::kInit;

  // 单独保护线程 id，供 Stop 在加生命周期锁前做自锁检查。
  mutable std::mutex thread_id_mutex_;
  std::thread::id loop_thread_id_;
  mutable std::mutex loop_threads_mutex_;
  std::vector<std::thread::id> io_thread_ids_;

  std::unique_ptr<te::net::EventLoopThread> loop_thread_;
  te::net::EventLoop* loop_ = nullptr;
  // 仅在 admin loop 线程创建与销毁。
  std::unique_ptr<te::net::HttpServer> http_server_;

  std::atomic<std::uint16_t> port_{0};
  std::atomic<bool> running_{false};
};

AdminHttpServer::AdminHttpServer(AdminHttpServerOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

AdminHttpServer::~AdminHttpServer() = default;

bool AdminHttpServer::RegisterRoute(std::string path, std::string method,
                                    RouteHandler handler) {
  return impl_->RegisterRoute(std::move(path), std::move(method),
                              std::move(handler));
}

bool AdminHttpServer::RegisterRoutes(std::vector<RouteDefinition> routes) {
  return impl_->RegisterRoutes(std::move(routes));
}

bool AdminHttpServer::RegisterGetRoute(std::string path, RouteHandler handler) {
  return impl_->RegisterRoute(std::move(path), "GET", std::move(handler));
}

bool AdminHttpServer::Start(std::string* error_message) {
  return impl_->Start(error_message);
}

void AdminHttpServer::Stop() {
  impl_->Stop();
}

std::uint16_t AdminHttpServer::Port() const {
  return impl_->Port();
}

bool AdminHttpServer::IsRunning() const {
  return impl_->IsRunning();
}

}  // namespace raftproxy

#endif  // RAFTPROXY_ENABLE_ADMIN_HTTP
