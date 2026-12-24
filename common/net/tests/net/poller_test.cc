#include "te/net/channel.h"
#include "te/net/epoll_poller.h"
#include "te/net/poll_poller.h"
#include "te/net/poller.h"

#include <iostream>
#include <memory>
#include <sys/socket.h>
#include <type_traits>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line,
           const char* context = nullptr) {
  if (!condition) {
    std::cerr << "line " << line;
    if (context != nullptr) {
      std::cerr << " [" << context << "]";
    }
    std::cerr << ": check failed: " << expression << '\n';
    ++failures;
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)
#define CHECK_CTX(expression, ctx) Check((expression), #expression, __LINE__, (ctx))

static_assert(!std::is_copy_constructible_v<te::net::Poller>);
static_assert(!std::is_copy_assignable_v<te::net::Poller>);
static_assert(!std::is_copy_constructible_v<te::net::EPollPoller>);
static_assert(!std::is_copy_assignable_v<te::net::EPollPoller>);
static_assert(!std::is_copy_constructible_v<te::net::PollPoller>);
static_assert(!std::is_copy_assignable_v<te::net::PollPoller>);

struct SocketPair {
  int fds[2] = {-1, -1};

  SocketPair() {
    const int rc = ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                                0, fds);
    CHECK(rc == 0);
  }

  ~SocketPair() {
    if (fds[0] >= 0) {
      ::close(fds[0]);
    }
    if (fds[1] >= 0) {
      ::close(fds[1]);
    }
  }

  SocketPair(const SocketPair&) = delete;
  SocketPair& operator=(const SocketPair&) = delete;

  bool WriteByte(char b) const {
    const ssize_t n = ::write(fds[1], &b, 1);
    return n == 1;
  }

  bool ReadByte(char* out) const {
    const ssize_t n = ::read(fds[0], out, 1);
    return n == 1;
  }
};

void BindToPoller(te::net::Channel& ch, te::net::Poller& poller) {
  ch.SetUpdateHandler([&poller](te::net::Channel* c) { poller.UpdateChannel(c); });
  ch.SetRemoveHandler([&poller](te::net::Channel* c) { poller.RemoveChannel(c); });
}

void RunPollerBehaviorTests(te::net::Poller& poller, const char* name) {
  using te::net::Channel;
  using te::net::Poller;
  using te::net::Timestamp;

  Poller::ChannelList active;

  // Empty poll returns immediately with no active channels.
  poller.Poll(0, &active);
  CHECK_CTX(active.empty(), name);

  // Add channel and verify HasChannel + idle Poll(0).
  SocketPair sp;
  Channel ch(nullptr, sp.fds[0]);
  BindToPoller(ch, poller);
  CHECK_CTX(!poller.HasChannel(&ch), name);

  char last_byte = '\0';
  int read_calls = 0;
  int write_calls = 0;
  Timestamp read_ts;
  ch.SetReadCallback([&](Timestamp ts) {
    ++read_calls;
    read_ts = ts;
    char b = '\0';
    if (sp.ReadByte(&b)) {
      last_byte = b;
    }
  });
  ch.SetWriteCallback([&]() { ++write_calls; });

  ch.EnableReading();
  CHECK_CTX(poller.HasChannel(&ch), name);

  active.clear();
  poller.Poll(0, &active);
  CHECK_CTX(active.empty(), name);

  // Write data -> Poll(100) returns active channel with POLLIN -> HandleEvent reads it.
  CHECK_CTX(sp.WriteByte('A'), name);
  active.clear();
  const Timestamp ts1 = poller.Poll(100, &active);
  CHECK_CTX(ts1.Valid(), name);
  CHECK_CTX(active.size() == 1, name);
  CHECK_CTX(active.front() == &ch, name);
  for (Channel* c : active) {
    c->HandleEvent(ts1);
  }
  CHECK_CTX(read_calls == 1, name);
  CHECK_CTX(last_byte == 'A', name);
  CHECK_CTX(read_ts == ts1, name);
  CHECK_CTX(write_calls == 0, name);

  // Modify to write-only (EnableWriting, DisableReading).
  ch.EnableWriting();
  ch.DisableReading();
  active.clear();
  const Timestamp ts2 = poller.Poll(100, &active);
  CHECK_CTX(active.size() == 1, name);
  CHECK_CTX(active.front() == &ch, name);
  for (Channel* c : active) {
    c->HandleEvent(ts2);
  }
  CHECK_CTX(write_calls == 1, name);
  CHECK_CTX(read_calls == 1, name);

  // DisableAll -> writing data must NOT make channel active in Poll(0).
  ch.DisableAll();
  CHECK_CTX(poller.HasChannel(&ch), name);
  CHECK_CTX(sp.WriteByte('B'), name);
  active.clear();
  poller.Poll(0, &active);
  CHECK_CTX(active.empty(), name);

  // Re-enable reading -> previously written byte is delivered.
  ch.EnableReading();
  active.clear();
  const Timestamp ts3 = poller.Poll(100, &active);
  CHECK_CTX(active.size() == 1, name);
  CHECK_CTX(active.front() == &ch, name);
  for (Channel* c : active) {
    c->HandleEvent(ts3);
  }
  CHECK_CTX(read_calls == 2, name);
  CHECK_CTX(last_byte == 'B', name);

  // RemoveChannel resets HasChannel and index.
  ch.DisableAll();
  ch.Remove();
  CHECK_CTX(!poller.HasChannel(&ch), name);
  CHECK_CTX(ch.Index() == -1, name);

  // Re-add the same channel after removal and verify it receives events again.
  ch.EnableReading();
  CHECK_CTX(poller.HasChannel(&ch), name);
  CHECK_CTX(sp.WriteByte('C'), name);
  active.clear();
  const Timestamp ts4 = poller.Poll(100, &active);
  CHECK_CTX(active.size() == 1, name);
  CHECK_CTX(active.front() == &ch, name);
  for (Channel* c : active) {
    c->HandleEvent(ts4);
  }
  CHECK_CTX(read_calls == 3, name);
  CHECK_CTX(last_byte == 'C', name);

  ch.DisableAll();
  ch.Remove();
  CHECK_CTX(!poller.HasChannel(&ch), name);
  CHECK_CTX(ch.Index() == -1, name);

  // Brand-new channel added with no events (IsNoneEvent() == true).
  SocketPair sp_none;
  Channel ch_none(nullptr, sp_none.fds[0]);
  BindToPoller(ch_none, poller);
  poller.UpdateChannel(&ch_none);
  CHECK_CTX(poller.HasChannel(&ch_none), name);
  CHECK_CTX(sp_none.WriteByte('N'), name);
  active.clear();
  poller.Poll(0, &active);
  CHECK_CTX(active.empty(), name);
  ch_none.EnableReading();
  active.clear();
  poller.Poll(100, &active);
  CHECK_CTX(active.size() == 1, name);
  CHECK_CTX(active.front() == &ch_none, name);
  char none_byte = '\0';
  CHECK_CTX(sp_none.ReadByte(&none_byte) && none_byte == 'N', name);
  ch_none.DisableAll();
  ch_none.Remove();
  CHECK_CTX(!poller.HasChannel(&ch_none), name);
  CHECK_CTX(ch_none.Index() == -1, name);

  // Fresh kNew channel with IsNoneEvent() == true must NOT report peer close.
  {
    SocketPair sp_none_hup;
    Channel ch_none_hup(nullptr, sp_none_hup.fds[0]);
    BindToPoller(ch_none_hup, poller);
    poller.UpdateChannel(&ch_none_hup);
    CHECK_CTX(poller.HasChannel(&ch_none_hup), name);
    ::close(sp_none_hup.fds[1]);
    sp_none_hup.fds[1] = -1;
    active.clear();
    poller.Poll(0, &active);
    CHECK_CTX(active.empty(), name);
    ch_none_hup.Remove();
    CHECK_CTX(!poller.HasChannel(&ch_none_hup), name);
    CHECK_CTX(ch_none_hup.Index() == -1, name);
  }

  // Calling DisableAll() twice must NOT re-arm EPOLLHUP/POLLHUP on peer close.
  {
    SocketPair sp_double_disable;
    Channel ch_dd(nullptr, sp_double_disable.fds[0]);
    BindToPoller(ch_dd, poller);
    ch_dd.EnableReading();
    ch_dd.DisableAll();
    ch_dd.DisableAll();
    ::close(sp_double_disable.fds[1]);
    sp_double_disable.fds[1] = -1;
    active.clear();
    poller.Poll(0, &active);
    CHECK_CTX(active.empty(), name);
    ch_dd.Remove();
    CHECK_CTX(!poller.HasChannel(&ch_dd), name);
    CHECK_CTX(ch_dd.Index() == -1, name);
  }

  // DisableReading(); DisableWriting(); sequence must NOT leave spurious HUP.
  {
    SocketPair sp_seq_disable;
    Channel ch_sd(nullptr, sp_seq_disable.fds[0]);
    BindToPoller(ch_sd, poller);
    ch_sd.EnableReading();
    ch_sd.EnableWriting();
    ch_sd.DisableReading();
    ch_sd.DisableWriting();
    ::close(sp_seq_disable.fds[1]);
    sp_seq_disable.fds[1] = -1;
    active.clear();
    poller.Poll(0, &active);
    CHECK_CTX(active.empty(), name);
    ch_sd.Remove();
    CHECK_CTX(!poller.HasChannel(&ch_sd), name);
    CHECK_CTX(ch_sd.Index() == -1, name);
  }

  // Multiple channels (>= 20) readable simultaneously: exercises EPollPoller
  // event buffer doubling past kInitEventListSize (16).
  constexpr int kNumPairs = 20;
  std::vector<std::unique_ptr<SocketPair>> pairs;
  std::vector<std::unique_ptr<Channel>> channels;
  pairs.reserve(kNumPairs);
  channels.reserve(kNumPairs);
  for (int i = 0; i < kNumPairs; ++i) {
    pairs.push_back(std::make_unique<SocketPair>());
    auto c = std::make_unique<Channel>(nullptr, pairs.back()->fds[0]);
    BindToPoller(*c, poller);
    c->EnableReading();
    CHECK_CTX(poller.HasChannel(c.get()), name);
    CHECK_CTX(pairs.back()->WriteByte(static_cast<char>('a' + i)), name);
    channels.push_back(std::move(c));
  }

  std::unordered_set<Channel*> seen;
  for (int attempt = 0; attempt < 5 && seen.size() < kNumPairs; ++attempt) {
    active.clear();
    poller.Poll(100, &active);
    for (Channel* c : active) {
      seen.insert(c);
    }
  }
  CHECK_CTX(seen.size() == kNumPairs, name);

  // Drain all bytes and remove all channels.
  for (int i = 0; i < kNumPairs; ++i) {
    char b = '\0';
    CHECK_CTX(pairs[static_cast<size_t>(i)]->ReadByte(&b), name);
    CHECK_CTX(b == static_cast<char>('a' + i), name);
    channels[static_cast<size_t>(i)]->DisableAll();
    channels[static_cast<size_t>(i)]->Remove();
    CHECK_CTX(!poller.HasChannel(channels[static_cast<size_t>(i)].get()), name);
    CHECK_CTX(channels[static_cast<size_t>(i)]->Index() == -1, name);
  }

  // Remove non-last channel while the last channel is in DisableAll state
  // (exercises PollPoller swap-with-back with negative fd = -orig_fd - 1).
  SocketPair s0;
  SocketPair s1;
  SocketPair s2;
  Channel c0(nullptr, s0.fds[0]);
  Channel c1(nullptr, s1.fds[0]);
  Channel c2(nullptr, s2.fds[0]);
  BindToPoller(c0, poller);
  BindToPoller(c1, poller);
  BindToPoller(c2, poller);

  c0.EnableReading();
  c1.EnableReading();
  c2.EnableReading();
  c2.DisableAll();  // Negative fd in PollPoller, kDeleted in EPollPoller.

  c0.DisableAll();
  c0.Remove();
  CHECK_CTX(!poller.HasChannel(&c0), name);
  CHECK_CTX(c0.Index() == -1, name);
  CHECK_CTX(poller.HasChannel(&c1), name);
  CHECK_CTX(poller.HasChannel(&c2), name);

  // Re-enable c2 (which was swapped into c0's slot in PollPoller) and verify
  // both c1 and c2 deliver events properly.
  c2.EnableReading();
  CHECK_CTX(s1.WriteByte('1'), name);
  CHECK_CTX(s2.WriteByte('2'), name);

  std::unordered_set<Channel*> seen2;
  active.clear();
  poller.Poll(100, &active);
  for (Channel* c : active) {
    seen2.insert(c);
  }
  CHECK_CTX(seen2.size() == 2, name);
  CHECK_CTX(seen2.count(&c1) == 1, name);
  CHECK_CTX(seen2.count(&c2) == 1, name);

  char b = '\0';
  CHECK_CTX(s1.ReadByte(&b) && b == '1', name);
  CHECK_CTX(s2.ReadByte(&b) && b == '2', name);

  c1.DisableAll();
  c1.Remove();
  c2.DisableAll();
  c2.Remove();
  CHECK_CTX(!poller.HasChannel(&c1), name);
  CHECK_CTX(!poller.HasChannel(&c2), name);
  CHECK_CTX(c1.Index() == -1, name);
  CHECK_CTX(c2.Index() == -1, name);
}

void TestEPollPollerIndexTransitions() {
  using te::net::Channel;
  using te::net::EPollPoller;

  constexpr int kNew = -1;
  constexpr int kAdded = 1;
  constexpr int kDeleted = 2;

  EPollPoller poller(nullptr);
  SocketPair sp;
  Channel ch(nullptr, sp.fds[0]);
  BindToPoller(ch, poller);

  CHECK(ch.Index() == kNew);

  ch.EnableReading();
  CHECK(ch.Index() == kAdded);
  CHECK(poller.HasChannel(&ch));

  ch.EnableWriting();
  CHECK(ch.Index() == kAdded);

  ch.DisableAll();
  CHECK(ch.Index() == kDeleted);
  CHECK(poller.HasChannel(&ch));

  ch.EnableReading();
  CHECK(ch.Index() == kAdded);
  CHECK(poller.HasChannel(&ch));

  // Remove directly from kAdded state.
  ch.DisableAll();
  CHECK(ch.Index() == kDeleted);
  ch.Remove();
  CHECK(ch.Index() == kNew);
  CHECK(!poller.HasChannel(&ch));

  // Also test Remove directly when index is kAdded.
  ch.EnableReading();
  CHECK(ch.Index() == kAdded);
  ch.Remove();
  CHECK(ch.Index() == kNew);
  CHECK(!poller.HasChannel(&ch));

  // Double DisableAll() keeps index at kDeleted with no spurious HUP wakeup.
  {
    SocketPair sp_dd;
    Channel ch_dd(nullptr, sp_dd.fds[0]);
    BindToPoller(ch_dd, poller);
    ch_dd.EnableReading();
    CHECK(ch_dd.Index() == kAdded);
    ch_dd.DisableAll();
    CHECK(ch_dd.Index() == kDeleted);
    ch_dd.DisableAll();
    CHECK(ch_dd.Index() == kDeleted);
    ::close(sp_dd.fds[1]);
    sp_dd.fds[1] = -1;
    te::net::Poller::ChannelList active;
    poller.Poll(0, &active);
    CHECK(active.empty());
    ch_dd.Remove();
    CHECK(ch_dd.Index() == kNew);
  }

  // Fresh kNew channel with IsNoneEvent() transitions to kDeleted (not kAdded)
  // and does not report peer close.
  {
    SocketPair sp_none;
    Channel ch_none(nullptr, sp_none.fds[0]);
    BindToPoller(ch_none, poller);
    CHECK(ch_none.Index() == kNew);
    poller.UpdateChannel(&ch_none);
    CHECK(ch_none.Index() == kDeleted);
    CHECK(poller.HasChannel(&ch_none));
    ::close(sp_none.fds[1]);
    sp_none.fds[1] = -1;
    te::net::Poller::ChannelList active;
    poller.Poll(0, &active);
    CHECK(active.empty());
    ch_none.Remove();
    CHECK(ch_none.Index() == kNew);
    CHECK(!poller.HasChannel(&ch_none));
  }
}

void TestNewDefaultPoller() {
  std::unique_ptr<te::net::Poller> poller(
      te::net::Poller::NewDefaultPoller(nullptr));
  CHECK(poller != nullptr);
}

}  // namespace

int main() {
  {
    te::net::EPollPoller epoll_poller(nullptr);
    RunPollerBehaviorTests(epoll_poller, "EPollPoller");
  }
  {
    te::net::PollPoller poll_poller(nullptr);
    RunPollerBehaviorTests(poll_poller, "PollPoller");
  }
  TestEPollPollerIndexTransitions();
  TestNewDefaultPoller();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
