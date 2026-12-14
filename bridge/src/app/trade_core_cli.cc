#include <charconv>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/rpc_client.h"
#include "trade_core.pb.h"
#include "tradebridge/server/trade_core_methods.h"

namespace {

template <typename Integer>
bool ParseNumber(std::string_view text, Integer* output) {
  if (text.empty() || output == nullptr) {
    return false;
  }
  Integer value{};
  const auto [end, error] = std::from_chars(
      text.data(), text.data() + text.size(), value);
  if (error != std::errc{} ||
      end != text.data() + text.size()) {
    return false;
  }
  *output = value;
  return true;
}

bool ParseEndpoint(
    std::string_view endpoint, std::string* host,
    std::uint16_t* port) {
  const std::size_t separator = endpoint.rfind(':');
  std::uint32_t parsed_port = 0;
  if (host == nullptr || port == nullptr ||
      separator == std::string_view::npos ||
      separator == 0 || separator + 1 == endpoint.size() ||
      !ParseNumber(endpoint.substr(separator + 1),
                   &parsed_port) ||
      parsed_port == 0 || parsed_port > 65535) {
    return false;
  }
  *host = std::string(endpoint.substr(0, separator));
  *port = static_cast<std::uint16_t>(parsed_port);
  return true;
}

template <typename Request, typename Response>
bool Call(
    std::string_view endpoint, std::uint32_t method_id,
    const Request& request, Response* response,
    std::string* error) {
  std::string host;
  std::uint16_t port = 0;
  if (!ParseEndpoint(endpoint, &host, &port)) {
    *error = "服务地址无效";
    return false;
  }
  struct Outcome {
    raftkv::Status status;
    raftkv::RpcFrame frame;
  };
  struct Connection {
    raftkv::EventLoop* loop{nullptr};
    raftkv::RpcClient* client{nullptr};
  };
  std::promise<Connection> connection_ready;
  std::future<Connection> connection_future =
      connection_ready.get_future();
  std::thread loop_thread(
      [host, port, &connection_ready] {
        raftkv::EventLoop loop;
        raftkv::RpcClient client(
            &loop, "trade-core-cli", host, port);
        client.Connect();
        connection_ready.set_value(
            Connection{.loop = &loop, .client = &client});
        loop.Loop();
      });
  const Connection connection = connection_future.get();
  const auto connected_deadline =
      std::chrono::steady_clock::now() +
      std::chrono::seconds(3);
  while (!connection.client->Connected() &&
         std::chrono::steady_clock::now() <
             connected_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!connection.client->Connected()) {
    connection.loop->RunInLoop([&connection] {
      connection.client->Disconnect();
      connection.loop->Quit();
    });
    loop_thread.join();
    *error = "无法连接交易核心";
    return false;
  }

  auto promise = std::make_shared<std::promise<Outcome>>();
  std::future<Outcome> future = promise->get_future();
  connection.client->Call(
      method_id, request,
      [promise](raftkv::Status status,
                const raftkv::RpcFrame& frame) {
        promise->set_value(
            Outcome{.status = std::move(status),
                    .frame = frame});
      },
      5000);
  const bool ready =
      future.wait_for(std::chrono::seconds(6)) ==
      std::future_status::ready;
  connection.loop->RunInLoop([&connection] {
    connection.client->Disconnect();
    connection.loop->Quit();
  });
  loop_thread.join();
  if (!ready) {
    *error = "交易核心 RPC 超时";
    return false;
  }
  Outcome outcome = future.get();
  if (!outcome.status.ok()) {
    *error = outcome.status.ToString();
    return false;
  }
  if (!response->ParseFromString(outcome.frame.payload)) {
    *error = "交易核心响应无法解析";
    return false;
  }
  return true;
}

bool ParseSide(
    const std::string& value, tradebridge::proto::Side* side) {
  if (value == "BUY") {
    *side = tradebridge::proto::SIDE_BUY;
    return true;
  }
  if (value == "SELL") {
    *side = tradebridge::proto::SIDE_SELL;
    return true;
  }
  return false;
}

bool ParseOrderType(
    const std::string& value,
    tradebridge::proto::OrderType* order_type) {
  if (value == "LIMIT") {
    *order_type = tradebridge::proto::ORDER_TYPE_LIMIT;
    return true;
  }
  if (value == "MARKET") {
    *order_type = tradebridge::proto::ORDER_TYPE_MARKET;
    return true;
  }
  if (value == "IOC") {
    *order_type = tradebridge::proto::ORDER_TYPE_IOC;
    return true;
  }
  if (value == "FOK") {
    *order_type = tradebridge::proto::ORDER_TYPE_FOK;
    return true;
  }
  return false;
}

void PrintUsage(const char* program) {
  std::cerr
      << "usage:\n"
      << "  " << program
      << " --endpoint=HOST:PORT status\n"
      << "  " << program
      << " --endpoint=HOST:PORT submit"
      << " --client-order-id=ID --req-id=N --account-id=N"
      << " --symbol-id=N --side=BUY|SELL"
      << " --order-type=LIMIT|MARKET|IOC|FOK"
      << " --price=N --qty=N [--timestamp-ns=N]\n"
      << "  " << program
      << " --endpoint=HOST:PORT cancel"
      << " --req-id=N --order-id=N --account-id=N"
      << " --symbol-id=N --side=BUY|SELL --qty=N"
      << " [--timestamp-ns=N]\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::string command;
  std::map<std::string, std::string> values;
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    if (argument == "--help" || argument == "-h") {
      PrintUsage(argv[0]);
      return 0;
    }
    if (argument.rfind("--", 0) != 0) {
      if (!command.empty()) {
        std::cerr << "多余的位置参数\n";
        return 2;
      }
      command = std::string(argument);
      continue;
    }
    const std::size_t separator = argument.find('=');
    if (separator == std::string_view::npos ||
        separator == 2 || separator + 1 == argument.size()) {
      std::cerr << "参数格式无效: " << argument << '\n';
      return 2;
    }
    values[std::string(argument.substr(2, separator - 2))] =
        std::string(argument.substr(separator + 1));
  }
  const auto endpoint_it = values.find("endpoint");
  if (endpoint_it == values.end() || command.empty()) {
    PrintUsage(argv[0]);
    return 2;
  }
  const std::string& endpoint = endpoint_it->second;

  if (command == "status") {
    tradebridge::proto::TradeCoreStatusRequest request;
    tradebridge::proto::TradeCoreStatusResponse response;
    std::string error;
    if (!Call(endpoint,
              tradebridge::kTradeCoreStatusRpcMethod,
              request, &response, &error)) {
      std::cerr << error << '\n';
      return 1;
    }
    std::cout
        << "state=" << response.state()
        << " accepting_orders="
        << (response.accepting_orders() ? "true" : "false")
        << " storage_ready="
        << (response.storage_ready() ? "true" : "false")
        << " config_written="
        << (response.config_written() ? "true" : "false")
        << " config_key=" << response.config_key()
        << " config_version=" << response.config_version()
        << " cluster_id=" << response.cluster_id()
        << " interface_revision="
        << response.interface_revision()
        << " risk_decisions=" << response.risk_decisions()
        << " oms_reports=" << response.oms_reports()
        << " feed_frames=" << response.feed_frames()
        << " feed_gaps=" << response.feed_gaps()
        << " match_journals=" << response.match_journals()
        << " match_snapshots=" << response.match_snapshots()
        << " match_persistence_failed="
        << (response.match_persistence_failed() ? "true"
                                                 : "false");
    if (!response.last_error().empty()) {
      std::cout << " last_error=" << response.last_error();
    }
    std::cout << '\n';
    return 0;
  }

  if (command != "submit" && command != "cancel") {
    std::cerr << "未知命令: " << command << '\n';
    return 2;
  }
  tradebridge::proto::SubmitOrderRequest request;
  request.set_command_type(
      command == "submit"
          ? tradebridge::proto::COMMAND_TYPE_NEW
          : tradebridge::proto::COMMAND_TYPE_CANCEL);
  if (command == "submit") {
    const auto client_id = values.find("client-order-id");
    if (client_id == values.end()) {
      std::cerr << "submit 缺少 client-order-id\n";
      return 2;
    }
    request.set_client_order_id(client_id->second);
  }
  const auto required_u64 =
      [&values](const char* key, std::uint64_t* output) {
        const auto found = values.find(key);
        return found != values.end() &&
               ParseNumber(found->second, output);
      };
  std::uint64_t req_id = 0;
  std::uint64_t account_id = 0;
  std::uint32_t symbol_id = 0;
  std::int64_t qty = 0;
  if (!required_u64("req-id", &req_id) ||
      !required_u64("account-id", &account_id) ||
      !ParseNumber(values["symbol-id"], &symbol_id) ||
      !ParseNumber(values["qty"], &qty)) {
    std::cerr << "派单必填数值参数无效\n";
    return 2;
  }
  request.set_req_id(req_id);
  request.set_account_id(account_id);
  request.set_symbol_id(symbol_id);
  request.set_qty(qty);
  tradebridge::proto::Side side;
  if (!ParseSide(values["side"], &side)) {
    std::cerr << "side 必须为 BUY 或 SELL\n";
    return 2;
  }
  request.set_side(side);
  tradebridge::proto::OrderType order_type =
      tradebridge::proto::ORDER_TYPE_LIMIT;
  if (command == "submit" &&
      !ParseOrderType(values["order-type"], &order_type)) {
    std::cerr << "order-type 无效\n";
    return 2;
  }
  request.set_order_type(order_type);
  if (command == "submit") {
    std::int64_t price = 0;
    if (!ParseNumber(values["price"], &price)) {
      std::cerr << "price 无效\n";
      return 2;
    }
    request.set_price(price);
  } else {
    std::uint64_t order_id = 0;
    if (!required_u64("order-id", &order_id)) {
      std::cerr << "cancel 缺少有效 order-id\n";
      return 2;
    }
    request.set_order_id(order_id);
  }
  std::uint64_t timestamp_ns =
      static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count());
  const auto timestamp = values.find("timestamp-ns");
  if (timestamp != values.end() &&
      !ParseNumber(timestamp->second, &timestamp_ns)) {
    std::cerr << "timestamp-ns 无效\n";
    return 2;
  }
  request.set_timestamp_ns(timestamp_ns);

  tradebridge::proto::SubmitOrderResponse response;
  std::string error;
  if (!Call(endpoint,
            tradebridge::kTradeCoreSubmitOrderRpcMethod,
            request, &response, &error)) {
    std::cerr << error << '\n';
    return 1;
  }
  std::cout << "accepted="
            << (response.accepted() ? "true" : "false")
            << " status=" << response.status()
            << " order_id=" << response.order_id()
            << " idempotency_reused="
            << (response.idempotency_reused() ? "true" : "false")
            << " risk_approved="
            << (response.risk_approved() ? "true" : "false")
            << " reject_reason=" << response.reject_reason();
  if (!response.error().empty()) {
    std::cout << " error=" << response.error();
  }
  std::cout << '\n';
  return response.accepted() ? 0 : 1;
}
