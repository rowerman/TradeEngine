#include "matchcore/ha/raftpd_lease_transport.h"

#include <charconv>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>

#include "pd.pb.h"
#include "raftkv/common/status.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/rpc_client.h"
#include "raftpd/common/pd_methods.h"

namespace matchcore::ha {
namespace {

bool ParseEndpoint(std::string_view endpoint,
                   std::string* host,
                   std::uint16_t* port) {
  const std::size_t sep = endpoint.rfind(':');
  if (sep == std::string_view::npos || sep == 0 ||
      sep + 1 == endpoint.size()) {
    return false;
  }
  std::uint32_t parsed_port = 0;
  const std::string_view port_str = endpoint.substr(sep + 1);
  const auto res = std::from_chars(
      port_str.data(), port_str.data() + port_str.size(), parsed_port);
  if (res.ec != std::errc{} ||
      res.ptr != port_str.data() + port_str.size() ||
      parsed_port == 0 ||
      parsed_port > std::numeric_limits<std::uint16_t>::max()) {
    return false;
  }
  *host = std::string(endpoint.substr(0, sep));
  *port = static_cast<std::uint16_t>(parsed_port);
  return true;
}

template <typename Request, typename Response>
raftkv::Status CallPdRpc(const std::string& endpoint,
                         std::uint32_t method_id,
                         const Request& request,
                         Response* response,
                         std::uint64_t timeout_ms) {
  std::string host;
  std::uint16_t port = 0;
  if (!ParseEndpoint(endpoint, &host, &port)) {
    return raftkv::Status::InvalidArgument("invalid pd endpoint: " + endpoint);
  }

  struct Outcome {
    raftkv::Status status;
    raftkv::RpcFrame frame;
  };
  auto outcome_promise = std::make_shared<std::promise<Outcome>>();
  std::future<Outcome> outcome_future = outcome_promise->get_future();

  std::promise<raftkv::EventLoop*> loop_ready;
  std::future<raftkv::EventLoop*> loop_future = loop_ready.get_future();
  std::unique_ptr<raftkv::RpcClient> client;
  std::thread io_thread([&] {
    raftkv::EventLoop loop;
    client = std::make_unique<raftkv::RpcClient>(
        &loop, "matchcore-lease-client", host, port);
    client->Connect();
    loop_ready.set_value(&loop);
    loop.Loop();
  });

  raftkv::EventLoop* loop = loop_future.get();
  const auto connect_deadline =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < connect_deadline) {
    if (client->Connected()) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  raftkv::Status rpc_status;
  if (!client->Connected()) {
    rpc_status = raftkv::Status::IOError("connect to pd timed out");
  } else {
    loop->RunInLoop([&] {
      client->Call(
          method_id, request,
          [outcome_promise](raftkv::Status status,
                            const raftkv::RpcFrame& frame) {
            outcome_promise->set_value(
                Outcome{std::move(status), frame});
          },
          timeout_ms);
    });

    if (outcome_future.wait_for(
            std::chrono::milliseconds(timeout_ms + 200)) !=
        std::future_status::ready) {
      rpc_status = raftkv::Status::Timeout("pd lease rpc timed out");
    } else {
      const Outcome outcome = outcome_future.get();
      if (!outcome.status.ok()) {
        rpc_status = outcome.status;
      } else if (outcome.frame.method_id != method_id ||
                 outcome.frame.msg_type !=
                     static_cast<std::uint8_t>(
                         raftkv::RpcMessageType::kResponse)) {
        rpc_status = raftkv::Status::Corruption("unexpected pd rpc frame");
      } else if (!response->ParseFromString(outcome.frame.payload)) {
        rpc_status =
            raftkv::Status::Corruption("invalid pd lease response payload");
      } else {
        rpc_status = raftkv::Status::OK();
      }
    }
  }

  std::promise<void> stop_done;
  std::future<void> stop_future = stop_done.get_future();
  loop->RunInLoop([&] {
    client->Disconnect();
    client.reset();
    loop->Quit();
    stop_done.set_value();
  });
  stop_future.get();
  io_thread.join();
  return rpc_status;
}

bool IsNotLeaderError(std::string_view error) {
  return error.find("NotLeader") != std::string_view::npos ||
         error.find("not leader") != std::string_view::npos;
}

}  // namespace

LeaseRpcResult RaftPdLeaseRpcTransport::Acquire(
    const std::string& endpoint,
    const std::string& group_id,
    const std::string& owner_id,
    std::uint64_t lease_ttl_ms,
    std::uint64_t timeout_ms) {
  raftpd::proto::AcquireLeaderLeaseRequest request;
  request.set_group_id(group_id);
  request.set_owner_id(owner_id);
  request.set_lease_ttl_ms(lease_ttl_ms);

  raftpd::proto::AcquireLeaderLeaseResponse response;
  const raftkv::Status status = CallPdRpc(
      endpoint, raftpd::kPdAcquireLeaderLeaseRpcMethod,
      request, &response, timeout_ms);
  LeaseRpcResult result;
  if (!status.ok()) {
    result.error = status.ToString();
    return result;
  }

  result.transport_ok = true;
  result.leader_hint = response.leader_hint();
  if (!response.error().empty()) {
    result.error = response.error();
    result.not_leader = IsNotLeaderError(response.error());
    return result;
  }

  result.accepted = response.granted();
  result.owner_id = response.owner_id();
  result.term_epoch = response.term_epoch();
  result.expires_at_ms = response.expires_at_ms();
  return result;
}

LeaseRpcResult RaftPdLeaseRpcTransport::Renew(
    const std::string& endpoint,
    const std::string& group_id,
    const std::string& owner_id,
    std::uint64_t term_epoch,
    std::uint64_t lease_ttl_ms,
    std::uint64_t timeout_ms) {
  raftpd::proto::RenewLeaderLeaseRequest request;
  request.set_group_id(group_id);
  request.set_owner_id(owner_id);
  request.set_term_epoch(term_epoch);
  request.set_lease_ttl_ms(lease_ttl_ms);

  raftpd::proto::RenewLeaderLeaseResponse response;
  const raftkv::Status status = CallPdRpc(
      endpoint, raftpd::kPdRenewLeaderLeaseRpcMethod,
      request, &response, timeout_ms);
  LeaseRpcResult result;
  if (!status.ok()) {
    result.error = status.ToString();
    return result;
  }

  result.transport_ok = true;
  result.leader_hint = response.leader_hint();
  if (!response.error().empty()) {
    result.error = response.error();
    result.not_leader = IsNotLeaderError(response.error());
    return result;
  }

  result.accepted = response.renewed();
  result.owner_id = response.owner_id();
  result.term_epoch = response.term_epoch();
  result.expires_at_ms = response.expires_at_ms();
  return result;
}

}  // namespace matchcore::ha
