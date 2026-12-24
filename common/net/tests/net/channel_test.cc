#include "te/net/channel.h"

#include "te/net/base/logging.h"

#include <iostream>
#include <memory>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    ++failures;
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

static_assert(!std::is_copy_constructible_v<te::net::Channel>);
static_assert(!std::is_copy_assignable_v<te::net::Channel>);

std::string g_log_buffer;

void CaptureLogOutput(const char* msg, int len) {
  g_log_buffer.append(msg, static_cast<size_t>(len));
}

struct ScopedLogCapture {
  ScopedLogCapture() : prev_level_(te::net::GetLogLevel()) {
    g_log_buffer.clear();
    te::net::SetLogLevel(te::net::Logger::kInfo);
    te::net::SetOutput(CaptureLogOutput);
  }
  ~ScopedLogCapture() {
    te::net::SetOutput(nullptr);
    te::net::SetLogLevel(prev_level_);
  }

  te::net::Logger::LogLevel prev_level_;
};

void TestEventMaskAndUpdateHandlers() {
  using te::net::Channel;

  Channel ch(nullptr, 42);
  CHECK(ch.OwnerLoop() == nullptr);
  CHECK(ch.Fd() == 42);
  CHECK(ch.Events() == 0);
  CHECK(ch.IsNoneEvent());
  CHECK(!ch.IsReading());
  CHECK(!ch.IsWriting());
  CHECK(ch.Index() == -1);

  ch.SetIndex(7);
  CHECK(ch.Index() == 7);
  ch.SetIndex(-1);
  CHECK(ch.Index() == -1);

  int update_calls = 0;
  int remove_calls = 0;
  Channel* last_updated = nullptr;
  Channel* last_removed = nullptr;

  ch.SetUpdateHandler([&](Channel* c) {
    ++update_calls;
    last_updated = c;
  });
  ch.SetRemoveHandler([&](Channel* c) {
    ++remove_calls;
    last_removed = c;
  });

  ch.EnableReading();
  CHECK(update_calls == 1);
  CHECK(last_updated == &ch);
  CHECK(!ch.IsNoneEvent());
  CHECK(ch.IsReading());
  CHECK(!ch.IsWriting());

  ch.EnableWriting();
  CHECK(update_calls == 2);
  CHECK(ch.IsReading());
  CHECK(ch.IsWriting());

  ch.DisableReading();
  CHECK(update_calls == 3);
  CHECK(!ch.IsReading());
  CHECK(ch.IsWriting());

  ch.DisableWriting();
  CHECK(update_calls == 4);
  CHECK(!ch.IsReading());
  CHECK(!ch.IsWriting());
  CHECK(ch.IsNoneEvent());

  ch.EnableReading();
  ch.EnableWriting();
  CHECK(update_calls == 6);
  CHECK(ch.IsReading());
  CHECK(ch.IsWriting());

  ch.DisableAll();
  CHECK(update_calls == 7);
  CHECK(ch.IsNoneEvent());
  CHECK(!ch.IsReading());
  CHECK(!ch.IsWriting());

  ch.Remove();
  CHECK(remove_calls == 1);
  CHECK(last_removed == &ch);
}

void TestEventDispatch() {
  using te::net::Channel;
  using te::net::Timestamp;

  ScopedLogCapture capture;
  Channel ch(nullptr, 9);

  int read_count = 0;
  int write_count = 0;
  int close_count = 0;
  int error_count = 0;
  Timestamp received_ts;

  ch.SetReadCallback([&](Timestamp ts) {
    ++read_count;
    received_ts = ts;
  });
  ch.SetWriteCallback([&]() { ++write_count; });
  ch.SetCloseCallback([&]() { ++close_count; });
  ch.SetErrorCallback([&]() { ++error_count; });

  const Timestamp t1(123456789);
  ch.SetRevents(POLLIN);
  ch.HandleEvent(t1);
  CHECK(read_count == 1);
  CHECK(received_ts == t1);
  CHECK(write_count == 0);
  CHECK(close_count == 0);
  CHECK(error_count == 0);

  const Timestamp t2(223456789);
  ch.SetRevents(POLLPRI);
  ch.HandleEvent(t2);
  CHECK(read_count == 2);
  CHECK(received_ts == t2);

#ifdef POLLRDHUP
  const Timestamp t3(323456789);
  ch.SetRevents(POLLRDHUP);
  ch.HandleEvent(t3);
  CHECK(read_count == 3);
  CHECK(received_ts == t3);
#endif

  ch.SetRevents(POLLOUT);
  ch.HandleEvent(Timestamp());
  CHECK(write_count == 1);

  // POLLHUP without POLLIN invokes close callback.
  ch.SetRevents(POLLHUP);
  ch.HandleEvent(Timestamp());
  CHECK(close_count == 1);
  CHECK(g_log_buffer.find("POLLHUP") != std::string::npos);

  // DoNotLogHup suppresses POLLHUP warning while still calling close callback.
  g_log_buffer.clear();
  ch.DoNotLogHup();
  ch.SetRevents(POLLHUP);
  ch.HandleEvent(Timestamp());
  CHECK(close_count == 2);
  CHECK(g_log_buffer.find("POLLHUP") == std::string::npos);

  // POLLHUP with POLLIN must NOT invoke close callback.
  ch.SetRevents(POLLHUP | POLLIN);
  ch.HandleEvent(t1);
  CHECK(close_count == 2);
  CHECK(read_count == 4);

  // POLLERR invokes error callback.
  ch.SetRevents(POLLERR);
  ch.HandleEvent(Timestamp());
  CHECK(error_count == 1);

  // POLLNVAL invokes error callback and logs warning.
  g_log_buffer.clear();
  ch.SetRevents(POLLNVAL);
  ch.HandleEvent(Timestamp());
  CHECK(error_count == 2);
  CHECK(g_log_buffer.find("POLLNVAL") != std::string::npos);

  // Multiple simultaneous events.
  const int prev_read = read_count;
  const int prev_write = write_count;
  const int prev_err = error_count;
  const int prev_close = close_count;
  const Timestamp t4(444444444);
  ch.SetRevents(POLLIN | POLLOUT | POLLERR);
  ch.HandleEvent(t4);
  CHECK(read_count == prev_read + 1);
  CHECK(received_ts == t4);
  CHECK(write_count == prev_write + 1);
  CHECK(error_count == prev_err + 1);
  CHECK(close_count == prev_close);

  // Unset callbacks are safely ignored.
  Channel empty(nullptr, 10);
  empty.SetRevents(POLLIN | POLLOUT | POLLERR | POLLHUP | POLLNVAL);
  empty.HandleEvent(Timestamp());
}

void TestExceptionResetsEventHandlingGuard() {
  using te::net::Channel;
  using te::net::Timestamp;

  ScopedLogCapture capture;
  {
    Channel ch(nullptr, 11);
    ch.SetReadCallback([](Timestamp) { throw std::runtime_error("boom"); });
    ch.SetRevents(POLLIN);
    bool caught = false;
    try {
      ch.HandleEvent(Timestamp());
    } catch (const std::runtime_error&) {
      caught = true;
    }
    CHECK(caught);
  }
  CHECK(g_log_buffer.find("event_handling_") == std::string::npos);
}

void TestTieLifetimeProtection() {
  using te::net::Channel;
  using te::net::Timestamp;

  struct Owner {
    explicit Owner(bool* destroyed_flag) : destroyed(destroyed_flag) {}
    ~Owner() { *destroyed = true; }
    bool* destroyed;
  };

  bool destroyed = false;
  int read_calls = 0;
  int write_calls = 0;
  int close_calls = 0;
  int error_calls = 0;

  Channel ch(nullptr, 12);
  ch.SetReadCallback([&](Timestamp) { ++read_calls; });
  ch.SetWriteCallback([&]() { ++write_calls; });
  ch.SetCloseCallback([&]() { ++close_calls; });
  ch.SetErrorCallback([&]() { ++error_calls; });

  auto owner = std::make_shared<Owner>(&destroyed);
  ch.Tie(owner);

  // While owner is alive, callbacks run normally.
  ch.SetRevents(POLLIN | POLLOUT);
  ch.HandleEvent(Timestamp(100));
  CHECK(read_calls == 1);
  CHECK(write_calls == 1);
  CHECK(!destroyed);

  // Once owner is destroyed, no callback runs for any event.
  owner.reset();
  CHECK(destroyed);
  ch.SetRevents(POLLIN | POLLOUT | POLLERR | POLLHUP | POLLNVAL);
  ch.HandleEvent(Timestamp(200));
  CHECK(read_calls == 1);
  CHECK(write_calls == 1);
  CHECK(close_calls == 0);
  CHECK(error_calls == 0);

  // Dropping the last external shared_ptr inside a callback keeps owner alive
  // until HandleEvent() returns.
  bool owner2_destroyed = false;
  bool alive_in_write = false;
  int write_calls2 = 0;
  auto owner2 = std::make_shared<Owner>(&owner2_destroyed);
  std::weak_ptr<Owner> weak_owner2 = owner2;

  Channel ch2(nullptr, 13);
  ch2.Tie(owner2);
  ch2.SetReadCallback([&](Timestamp) {
    owner2.reset();
    // Guard inside HandleEvent() must keep owner2 alive.
    CHECK(!owner2_destroyed);
    CHECK(!weak_owner2.expired());
  });
  ch2.SetWriteCallback([&]() {
    ++write_calls2;
    alive_in_write = !owner2_destroyed && !weak_owner2.expired();
  });

  ch2.SetRevents(POLLIN | POLLOUT);
  ch2.HandleEvent(Timestamp(300));
  CHECK(write_calls2 == 1);
  CHECK(alive_in_write);
  CHECK(owner2_destroyed);
  CHECK(weak_owner2.expired());
}

void TestEventsToString() {
  using te::net::Channel;

  Channel ch(nullptr, 55);
  const std::string empty_events = ch.EventsToString();
  CHECK(!empty_events.empty());
  CHECK(empty_events.find("55") != std::string::npos);

  ch.EnableReading();
  ch.EnableWriting();
  const std::string ev = ch.EventsToString();
  CHECK(ev.find("55") != std::string::npos);
  CHECK(ev.find("IN") != std::string::npos);
  CHECK(ev.find("PRI") != std::string::npos);
  CHECK(ev.find("OUT") != std::string::npos);

  int rev = POLLIN | POLLPRI | POLLOUT | POLLHUP | POLLERR | POLLNVAL;
#ifdef POLLRDHUP
  rev |= POLLRDHUP;
#endif
  ch.SetRevents(rev);
  const std::string rev_str = ch.ReventsToString();
  CHECK(rev_str.find("55") != std::string::npos);
  CHECK(rev_str.find("IN") != std::string::npos);
  CHECK(rev_str.find("PRI") != std::string::npos);
  CHECK(rev_str.find("OUT") != std::string::npos);
  CHECK(rev_str.find("HUP") != std::string::npos);
#ifdef POLLRDHUP
  CHECK(rev_str.find("RDHUP") != std::string::npos);
#endif
  CHECK(rev_str.find("ERR") != std::string::npos);
  CHECK(rev_str.find("NVAL") != std::string::npos);

  ch.DisableAll();
  ch.Remove();
}

}  // namespace

int main() {
  TestEventMaskAndUpdateHandlers();
  TestEventDispatch();
  TestExceptionResetsEventHandlingGuard();
  TestTieLifetimeProtection();
  TestEventsToString();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
