#include "te/net/codec/length_header_codec.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/base/timestamp.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_client.h"
#include "te/net/tcp_server.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

std::atomic<int> failures{0};

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

static_assert(!std::is_copy_constructible_v<te::net::LengthHeaderCodec>);
static_assert(!std::is_copy_assignable_v<te::net::LengthHeaderCodec>);

using te::net::Buffer;
using te::net::LengthHeaderCodec;
using te::net::TcpConnectionPtr;
using te::net::Timestamp;

template <typename Pred>
bool WaitUntil(Pred pred, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}

std::string MakePatternPayload(size_t size, uint32_t seed) {
  std::string out;
  out.resize(size);
  uint32_t x = seed * 2654435761u + 1u;
  for (size_t i = 0; i < size; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    out[i] = static_cast<char>(x & 0xffu);
  }
  return out;
}

void TestEmptyAndPartialHeader() {
  std::vector<std::string> received;
  int error_count = 0;
  LengthHeaderCodec codec(
      [&](const TcpConnectionPtr&, const std::string& msg, Timestamp) {
        received.push_back(msg);
      },
      LengthHeaderCodec::kDefaultMaxMessageLength,
      [&](const TcpConnectionPtr&, Buffer*, Timestamp, int32_t) {
        ++error_count;
      });

  Buffer buf;
  std::string decoded = "sentinel";

  // Empty buffer.
  CHECK(codec.TryDecode(&buf, &decoded) ==
        LengthHeaderCodec::DecodeStatus::kIncomplete);
  CHECK(decoded == "sentinel");
  codec.OnMessage(nullptr, &buf, Timestamp::Now());
  CHECK(received.empty());
  CHECK(error_count == 0);
  CHECK(buf.ReadableBytes() == 0);

  // Partial headers: 1, 2, 3 bytes.
  const char partial[] = {0x00, 0x00, 0x00};
  for (size_t i = 0; i < 3; ++i) {
    buf.Append(&partial[i], 1);
    CHECK(buf.ReadableBytes() == i + 1);
    CHECK(codec.TryDecode(&buf, &decoded) ==
          LengthHeaderCodec::DecodeStatus::kIncomplete);
    codec.OnMessage(nullptr, &buf, Timestamp::Now());
    CHECK(buf.ReadableBytes() == i + 1);
    CHECK(received.empty());
    CHECK(error_count == 0);
  }

  // Complete header for length 2 (total 4 bytes header, 0 bytes payload).
  const char last_header_byte = 0x02;
  buf.Append(&last_header_byte, 1);
  CHECK(buf.ReadableBytes() == 4);
  CHECK(codec.TryDecode(&buf, &decoded) ==
        LengthHeaderCodec::DecodeStatus::kIncomplete);
  codec.OnMessage(nullptr, &buf, Timestamp::Now());
  CHECK(buf.ReadableBytes() == 4);
  CHECK(received.empty());
  CHECK(error_count == 0);
}

void TestPartialPayload() {
  std::vector<std::string> received;
  LengthHeaderCodec codec(
      [&](const TcpConnectionPtr&, const std::string& msg, Timestamp) {
        received.push_back(msg);
      });

  Buffer wire;
  const std::string payload = "hello world, framed!";
  CHECK(codec.Encode(payload, &wire));
  CHECK(wire.ReadableBytes() == LengthHeaderCodec::kHeaderLen + payload.size());

  Buffer input;
  const char* raw = wire.Peek();
  const size_t total = wire.ReadableBytes();
  for (size_t i = 0; i < total - 1; ++i) {
    input.Append(&raw[i], 1);
    std::string decoded;
    CHECK(codec.TryDecode(&input, &decoded) ==
          LengthHeaderCodec::DecodeStatus::kIncomplete);
    codec.OnMessage(nullptr, &input, Timestamp::Now());
    CHECK(received.empty());
    CHECK(input.ReadableBytes() == i + 1);
  }

  // Final byte completes the frame.
  input.Append(&raw[total - 1], 1);
  codec.OnMessage(nullptr, &input, Timestamp::Now());
  CHECK(received.size() == 1);
  if (received.size() == 1) {
    CHECK(received[0] == payload);
  }
  CHECK(input.ReadableBytes() == 0);
}

void TestZeroLengthMessage() {
  std::vector<std::string> received;
  LengthHeaderCodec codec(
      [&](const TcpConnectionPtr&, const std::string& msg, Timestamp) {
        received.push_back(msg);
      });

  Buffer buf;
  CHECK(codec.Encode(std::string_view{}, &buf));
  CHECK(buf.ReadableBytes() == LengthHeaderCodec::kHeaderLen);
  CHECK(buf.PeekInt32() == 0);

  std::string decoded = "non-empty";
  CHECK(codec.TryDecode(&buf, &decoded) == LengthHeaderCodec::DecodeStatus::kOk);
  CHECK(decoded.empty());
  CHECK(buf.ReadableBytes() == 0);

  // Also via OnMessage with multiple zero-length frames.
  CHECK(codec.Encode("", &buf));
  CHECK(codec.Encode("", &buf));
  codec.OnMessage(nullptr, &buf, Timestamp::Now());
  CHECK(received.size() == 2);
  if (received.size() == 2) {
    CHECK(received[0].empty());
    CHECK(received[1].empty());
  }
  CHECK(buf.ReadableBytes() == 0);

  // max_message_length == 0 permits empty frame and rejects 1-byte frame.
  LengthHeaderCodec zero_max_codec(0);
  CHECK(zero_max_codec.MaxMessageLength() == 0);
  Buffer zero_buf;
  CHECK(zero_max_codec.Encode("", &zero_buf));
  CHECK(!zero_max_codec.Encode("x", &zero_buf));
  std::string empty_out = "x";
  CHECK(zero_max_codec.TryDecode(&zero_buf, &empty_out) ==
        LengthHeaderCodec::DecodeStatus::kOk);
  CHECK(empty_out.empty());
}

void TestMultipleBackToBackMessages() {
  const std::vector<std::string> expected = {
      "",
      "a",
      "short message",
      std::string("\x00\x01\x02\xff\xfe", 5),
      MakePatternPayload(5000, 42),
      "",
      "tail",
  };

  Buffer buf;
  std::vector<std::string> on_msg_received;
  std::vector<Timestamp> timestamps;
  LengthHeaderCodec codec(
      [&](const TcpConnectionPtr&, const std::string& msg, Timestamp ts) {
        on_msg_received.push_back(msg);
        timestamps.push_back(ts);
      });

  for (const auto& msg : expected) {
    CHECK(codec.Encode(msg, &buf));
  }

  // Test TryDecode draining all frames first on a copy.
  Buffer try_buf;
  try_buf.Append(buf.Peek(), buf.ReadableBytes());
  std::vector<std::string> try_received;
  std::string frame;
  while (true) {
    const auto status = codec.TryDecode(&try_buf, &frame);
    if (status == LengthHeaderCodec::DecodeStatus::kIncomplete) {
      break;
    }
    CHECK(status == LengthHeaderCodec::DecodeStatus::kOk);
    try_received.push_back(frame);
  }
  CHECK(try_received == expected);
  CHECK(try_buf.ReadableBytes() == 0);

  // Test OnMessage draining all frames in one call.
  const Timestamp ts = Timestamp::FromUnixTime(1700000000, 123456);
  codec.OnMessage(nullptr, &buf, ts);
  CHECK(on_msg_received == expected);
  CHECK(timestamps.size() == expected.size());
  for (const auto& got_ts : timestamps) {
    CHECK(got_ts == ts);
  }
  CHECK(buf.ReadableBytes() == 0);
}

void TestRandomChunking() {
  std::mt19937 rng(0x5f3759dfu);
  std::uniform_int_distribution<size_t> size_dist(0, 12 * 1024);
  std::uniform_int_distribution<size_t> chunk_dist(1, 4096);

  std::vector<std::string> originals;
  // Deterministic edge sizes covering empty, small, medium, and >4KB.
  const std::vector<size_t> fixed_sizes = {
      0, 1, 2, 3, 4, 7, 16, 63, 255, 1023, 1024, 1025, 4095, 4096, 4097, 8192,
      16384};
  for (size_t i = 0; i < fixed_sizes.size(); ++i) {
    originals.push_back(
        MakePatternPayload(fixed_sizes[i], static_cast<uint32_t>(i + 1)));
  }
  for (uint32_t i = 0; i < 64; ++i) {
    originals.push_back(MakePatternPayload(size_dist(rng), i + 100));
  }

  std::vector<std::string> decoded;
  int error_count = 0;
  LengthHeaderCodec codec(
      [&](const TcpConnectionPtr&, const std::string& msg, Timestamp) {
        decoded.push_back(msg);
      },
      LengthHeaderCodec::kDefaultMaxMessageLength,
      [&](const TcpConnectionPtr&, Buffer*, Timestamp, int32_t) {
        ++error_count;
      });

  Buffer wire;
  for (const auto& msg : originals) {
    CHECK(codec.Encode(msg, &wire));
  }

  Buffer stream;
  size_t offset = 0;
  const char* raw = wire.Peek();
  const size_t total = wire.ReadableBytes();
  while (offset < total) {
    const size_t chunk = std::min(chunk_dist(rng), total - offset);
    stream.Append(raw + offset, chunk);
    offset += chunk;
    codec.OnMessage(nullptr, &stream, Timestamp::Now());
  }

  CHECK(error_count == 0);
  CHECK(stream.ReadableBytes() == 0);
  CHECK(decoded == originals);
}

void TestInvalidLengthsAndBounds() {
  // Constructor rejects negative max_message_length.
  bool threw = false;
  try {
    LengthHeaderCodec invalid(-1);
    (void)invalid;
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);

  constexpr int32_t kMaxLen = 1024;
  std::vector<int32_t> error_lens;
  std::vector<std::string> received;
  LengthHeaderCodec codec(
      [&](const TcpConnectionPtr&, const std::string& msg, Timestamp) {
        received.push_back(msg);
      },
      kMaxLen,
      [&](const TcpConnectionPtr&, Buffer*, Timestamp, int32_t len) {
        error_lens.push_back(len);
      });

  const std::vector<int32_t> bad_lengths = {
      -1,
      -42,
      std::numeric_limits<int32_t>::min(),
      kMaxLen + 1,
      std::numeric_limits<int32_t>::max(),
  };

  Buffer buf;
  for (int32_t bad_len : bad_lengths) {
    buf.RetrieveAll();
    buf.AppendInt32(bad_len);
    buf.Append("trailing");
    const size_t before = buf.ReadableBytes();

    std::string out = "keep";
    CHECK(codec.TryDecode(&buf, &out) ==
          LengthHeaderCodec::DecodeStatus::kInvalidLength);
    CHECK(out == "keep");
    CHECK(buf.ReadableBytes() == before);

    const size_t errors_before = error_lens.size();
    codec.OnMessage(nullptr, &buf, Timestamp::Now());
    CHECK(error_lens.size() == errors_before + 1);
    CHECK(error_lens.back() == bad_len);
    // Error handler didn't drain buf, and OnMessage must break instead of spin.
    CHECK(buf.ReadableBytes() == before);
  }
  CHECK(received.empty());

  // Null pointer guards.
  Buffer dummy;
  std::string out;
  CHECK(codec.TryDecode(nullptr, &out) ==
        LengthHeaderCodec::DecodeStatus::kInvalidLength);
  CHECK(codec.TryDecode(&dummy, nullptr) ==
        LengthHeaderCodec::DecodeStatus::kInvalidLength);
  CHECK(!codec.Encode("hi", nullptr));
  CHECK(!codec.Send(nullptr, "hi"));
  codec.OnMessage(nullptr, nullptr, Timestamp::Now());

  // Oversized Encode fails without modifying output buffer.
  const std::string too_big(static_cast<size_t>(kMaxLen) + 1, 'z');
  CHECK(!codec.Encode(too_big, &dummy));
  CHECK(dummy.ReadableBytes() == 0);

  // Max-INT32 configured codec handles INT32_MAX header with short buffer
  // without integer overflow.
  LengthHeaderCodec max_codec(std::numeric_limits<int32_t>::max());
  Buffer huge_hdr;
  huge_hdr.AppendInt32(std::numeric_limits<int32_t>::max());
  huge_hdr.Append("tiny");
  CHECK(max_codec.TryDecode(&huge_hdr, &out) ==
        LengthHeaderCodec::DecodeStatus::kIncomplete);
  CHECK(huge_hdr.ReadableBytes() == LengthHeaderCodec::kHeaderLen + 4);
}

void TestLoopbackRoundTrip() {
  constexpr int32_t kMaxMsgLen = 128 * 1024;
  std::atomic<int> srv_errors{0};
  LengthHeaderCodec srv_codec(kMaxMsgLen);
  srv_codec.SetMessageCallback(
      [&srv_codec](const TcpConnectionPtr& conn, const std::string& msg,
                   Timestamp) { CHECK(srv_codec.Send(conn, msg)); });
  srv_codec.SetErrorCallback(
      [&](const TcpConnectionPtr& conn, Buffer*, Timestamp, int32_t) {
        srv_errors.fetch_add(1, std::memory_order_relaxed);
        conn->Shutdown();
      });

  std::mutex mu;
  std::vector<std::string> echoed;
  std::atomic<int> cli_conn{0};
  std::atomic<int> cli_disc{0};

  LengthHeaderCodec cli_codec(
      [&](const TcpConnectionPtr&, const std::string& msg, Timestamp) {
        std::lock_guard<std::mutex> lock(mu);
        echoed.push_back(msg);
      },
      kMaxMsgLen);

  te::net::EventLoopThread srv_thread(nullptr, "CodecSrv");
  te::net::EventLoopThread cli_thread(nullptr, "CodecCli");
  te::net::EventLoop* srv_loop = srv_thread.StartLoop();
  te::net::EventLoop* cli_loop = cli_thread.StartLoop();

  std::unique_ptr<te::net::TcpServer> server;
  te::net::CountDownLatch started(1);
  uint16_t port = 0;
  srv_loop->RunInLoop([&]() {
    server = std::make_unique<te::net::TcpServer>(
        srv_loop, te::net::InetAddress(0, true, false), "CodecEchoServer");
    server->SetMessageCallback([&srv_codec](const TcpConnectionPtr& conn,
                                            Buffer* buf, Timestamp ts) {
      srv_codec.OnMessage(conn, buf, ts);
    });
    CHECK(server->Start());
    port = server->LocalAddress().Port();
    started.CountDown();
  });
  started.Wait();
  CHECK(port > 0);

  te::net::TcpClient client(cli_loop,
                            te::net::InetAddress("127.0.0.1", port, false),
                            "CodecClient");
  client.SetConnectionCallback([&](const TcpConnectionPtr& conn) {
    if (conn->Connected()) {
      cli_conn.fetch_add(1, std::memory_order_relaxed);
    } else {
      cli_disc.fetch_add(1, std::memory_order_relaxed);
    }
  });
  client.SetMessageCallback(
      [&cli_codec](const TcpConnectionPtr& conn, Buffer* buf, Timestamp ts) {
        cli_codec.OnMessage(conn, buf, ts);
      });

  client.Connect();
  CHECK(WaitUntil([&]() { return cli_conn.load() == 1; },
                  std::chrono::milliseconds(2000)));
  auto conn = client.Connection();
  CHECK(conn != nullptr);

  const std::vector<std::string> payloads = {
      "",
      "ping",
      "hello length-header codec",
      std::string("\x00\xff\x7f\x80", 4),
      MakePatternPayload(70 * 1024, 999),
  };

  if (conn) {
    // Oversized Send must return false and not corrupt the stream.
    const std::string oversized(static_cast<size_t>(kMaxMsgLen) + 1, 'X');
    CHECK(!cli_codec.Send(conn, oversized));

    for (const auto& payload : payloads) {
      CHECK(cli_codec.Send(conn, payload));
    }
  }

  CHECK(WaitUntil(
      [&]() {
        std::lock_guard<std::mutex> lock(mu);
        return echoed.size() == payloads.size();
      },
      std::chrono::milliseconds(3000)));
  {
    std::lock_guard<std::mutex> lock(mu);
    CHECK(echoed == payloads);
  }
  CHECK(srv_errors.load() == 0);
  conn.reset();

  client.Disconnect();
  CHECK(WaitUntil([&]() { return cli_disc.load() == 1; },
                  std::chrono::milliseconds(2000)));

  te::net::CountDownLatch stopped(1);
  srv_loop->RunInLoop([&]() {
    server.reset();
    stopped.CountDown();
  });
  stopped.Wait();
}

void TestDefaultErrorCallbackShutsDownConnection() {
  // No custom ErrorCallback: invalid frame must log and Shutdown() conn.
  LengthHeaderCodec srv_codec(
      [](const TcpConnectionPtr&, const std::string&, Timestamp) {}, 64);

  std::atomic<int> srv_disc{0};
  std::atomic<int> cli_conn{0};
  std::atomic<int> cli_disc{0};

  te::net::EventLoopThread srv_thread(nullptr, "CodecErrSrv");
  te::net::EventLoopThread cli_thread(nullptr, "CodecErrCli");
  te::net::EventLoop* srv_loop = srv_thread.StartLoop();
  te::net::EventLoop* cli_loop = cli_thread.StartLoop();

  std::unique_ptr<te::net::TcpServer> server;
  te::net::CountDownLatch started(1);
  uint16_t port = 0;
  srv_loop->RunInLoop([&]() {
    server = std::make_unique<te::net::TcpServer>(
        srv_loop, te::net::InetAddress(0, true, false), "CodecErrServer");
    server->SetConnectionCallback([&](const TcpConnectionPtr& conn) {
      if (!conn->Connected()) {
        srv_disc.fetch_add(1, std::memory_order_relaxed);
      }
    });
    server->SetMessageCallback([&srv_codec](const TcpConnectionPtr& conn,
                                            Buffer* buf, Timestamp ts) {
      srv_codec.OnMessage(conn, buf, ts);
    });
    CHECK(server->Start());
    port = server->LocalAddress().Port();
    started.CountDown();
  });
  started.Wait();
  CHECK(port > 0);

  te::net::TcpClient client(cli_loop,
                            te::net::InetAddress("127.0.0.1", port, false),
                            "CodecBadClient");
  client.SetConnectionCallback([&](const TcpConnectionPtr& conn) {
    if (conn->Connected()) {
      cli_conn.fetch_add(1, std::memory_order_relaxed);
    } else {
      cli_disc.fetch_add(1, std::memory_order_relaxed);
    }
  });

  client.Connect();
  CHECK(WaitUntil([&]() { return cli_conn.load() == 1; },
                  std::chrono::milliseconds(2000)));
  auto conn = client.Connection();
  CHECK(conn != nullptr);
  if (conn) {
    Buffer bad;
    bad.AppendInt32(-123);
    conn->Send(&bad);
  }
  conn.reset();

  // Server shuts down the write side upon invalid header; client sees EOF.
  CHECK(WaitUntil(
      [&]() { return cli_disc.load() == 1 && srv_disc.load() == 1; },
      std::chrono::milliseconds(2000)));

  client.Disconnect();
  te::net::CountDownLatch stopped(1);
  srv_loop->RunInLoop([&]() {
    server.reset();
    stopped.CountDown();
  });
  stopped.Wait();
}

}  // namespace

int main() {
  TestEmptyAndPartialHeader();
  TestPartialPayload();
  TestZeroLengthMessage();
  TestMultipleBackToBackMessages();
  TestRandomChunking();
  TestInvalidLengthsAndBounds();
  TestLoopbackRoundTrip();
  TestDefaultErrorCallbackShutsDownConnection();

  if (failures.load() != 0) {
    std::cerr << "codec_test failed with " << failures.load() << " failure(s)\n";
    return 1;
  }
  std::cout << "codec_test passed\n";
  return 0;
}
