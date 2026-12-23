#include "omsledger/coro/epoch_fence.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <variant>
#include <vector>

#include "matchcore/ha/standby_runner.h"

namespace {

using namespace std::chrono_literals;

struct WireEnvelope {
  std::uint64_t seq_no{0};
  std::uint64_t term_epoch{0};
  std::int64_t qty{0};
  std::uint8_t is_feed{0};
};

bool WriteAll(int fd, const void* data, std::size_t size) {
  const auto* ptr = static_cast<const unsigned char*>(data);
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t n = ::write(fd, ptr + offset, size - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool ReadExact(int fd, void* data, std::size_t size, int timeout_ms) {
  auto* ptr = static_cast<unsigned char*>(data);
  std::size_t offset = 0;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (offset < size) {
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now())
            .count();
    if (remaining <= 0) {
      return false;
    }
    pollfd pfd{.fd = fd, .events = POLLIN | POLLHUP, .revents = 0};
    const int ready = ::poll(&pfd, 1, static_cast<int>(remaining));
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    if (ready <= 0) {
      return false;
    }
    const ssize_t n = ::read(fd, ptr + offset, size - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n == 0) {
      return false;
    }
    if (errno != EINTR) {
      return false;
    }
  }
  return true;
}

// 严格保护子进程 PID，绝不允许对 <= 0 的 PID 调用 kill/waitpid。
void SafeKillAndReap(pid_t& pid, int sig) noexcept {
  if (pid <= 0) {
    return;
  }
  static_cast<void>(::kill(pid, sig));
  int status = 0;
  static_cast<void>(::waitpid(pid, &status, 0));
  pid = -1;
}

TEST(EpochFenceTest, DropsStaleMatchEventsAndMarketFrames) {
  omsledger::coro::EpochFence oms_fence;
  omsledger::coro::EpochFence feed_fence;

  trading::OrderAckEvent ack_e1;
  ack_e1.meta.term_epoch = 1;
  ack_e1.meta.seq_no = 1;
  EXPECT_TRUE(oms_fence.Accept(trading::MatchEvent{ack_e1}));
  EXPECT_EQ(oms_fence.max_seen_epoch(), 1U);

  trading::TradeEvent trade_e2;
  trade_e2.meta.term_epoch = 2;
  trade_e2.meta.seq_no = 2;
  EXPECT_TRUE(oms_fence.Accept(trading::MatchEvent{trade_e2}));
  EXPECT_EQ(oms_fence.max_seen_epoch(), 2U);

  // 陈旧主节点 epoch=1 的回报必须被 100% 拦截。
  trading::OrderCanceledEvent stale_cancel;
  stale_cancel.meta.term_epoch = 1;
  EXPECT_FALSE(oms_fence.Accept(trading::MatchEvent{stale_cancel}));
  trading::OrderRejectedEvent stale_reject;
  stale_reject.meta.term_epoch = 0;
  EXPECT_FALSE(oms_fence.Accept(trading::MatchEvent{stale_reject}));

  EXPECT_EQ(oms_fence.accepted_count(), 2U);
  EXPECT_EQ(oms_fence.dropped_count(), 2U);

  trading::MarketFeedFrame frame;
  frame.meta.term_epoch = 2;
  EXPECT_TRUE(feed_fence.Accept(frame));
  frame.meta.term_epoch = 1;
  EXPECT_FALSE(feed_fence.Accept(frame));
  EXPECT_EQ(feed_fence.accepted_count(), 1U);
  EXPECT_EQ(feed_fence.dropped_count(), 1U);

  // 控制面抬高下限后，旧 epoch=2 报文同样被拦截。
  feed_fence.AdvanceFloor(3);
  frame.meta.term_epoch = 2;
  EXPECT_FALSE(feed_fence.Accept(frame));
  frame.meta.term_epoch = 3;
  EXPECT_TRUE(feed_fence.Accept(frame));
}

TEST(HaFailoverChaosTest, KillPrimarySubsecondTakeoverAndZombieSigStopFence) {
  ::signal(SIGPIPE, SIG_IGN);

  // 场景 1：高压输出期间 kill -9 主撮合进程，验证备机亚秒级接管（RTO < 1s）。
  int primary_pipe[2]{-1, -1};
  ASSERT_EQ(::pipe(primary_pipe), 0);
  pid_t primary_pid = ::fork();
  ASSERT_GE(primary_pid, 0);
  if (primary_pid == 0) {
    ::close(primary_pipe[0]);
    for (std::uint64_t seq = 1; seq <= 100'000; ++seq) {
      const WireEnvelope env{.seq_no = seq, .term_epoch = 1, .qty = 10, .is_feed = 0};
      if (!WriteAll(primary_pipe[1], &env, sizeof(env))) {
        break;
      }
      if (seq % 10 == 0) {
        ::usleep(100);
      }
    }
    ::close(primary_pipe[1]);
    ::_exit(0);
  }
  ::close(primary_pipe[1]);

  omsledger::coro::EpochFence oms_fence;
  omsledger::coro::EpochFence feed_fence;
  std::uint64_t last_applied_seq = 0;
  std::int64_t total_accepted_qty = 0;

  WireEnvelope env{};
  while (last_applied_seq < 50 &&
         ReadExact(primary_pipe[0], &env, sizeof(env), 2000)) {
    trading::TradeEvent trade;
    trade.meta.seq_no = env.seq_no;
    trade.meta.term_epoch = env.term_epoch;
    if (oms_fence.Accept(trading::MatchEvent{trade})) {
      last_applied_seq = env.seq_no;
      total_accepted_qty += env.qty;
    }
  }
  ASSERT_GE(last_applied_seq, 50U);

  // 强杀主撮合进程并计时至备机发出第一笔新 epoch=2 报文。
  const auto failover_start = std::chrono::steady_clock::now();
  SafeKillAndReap(primary_pid, SIGKILL);
  ::close(primary_pipe[0]);

  bool standby_leader = true;
  std::uint64_t standby_epoch = 2;
  matchcore::ha::StandbyEgressGate standby_gate(matchcore::ha::EpochAuthority{
      .is_leader = [&] { return standby_leader; },
      .current_epoch = [&] { return standby_epoch; },
  });
  standby_leader = false;
  // 备机在切换前已静默消费至 last_applied_seq。
  for (std::uint64_t seq = 1; seq <= last_applied_seq; ++seq) {
    trading::TradeEvent trade;
    trade.meta.seq_no = seq;
    standby_gate.ProcessOutput(
        matchcore::ShardOutput{.seq_num = seq, .payload = trade}, nullptr);
  }
  // 备机获选新主，从 last_applied_seq + 1 无缝接管并打上 epoch = 2。
  standby_leader = true;
  std::chrono::steady_clock::time_point first_takeover_time{};
  std::size_t failover_emitted = 0;
  for (std::uint64_t seq = last_applied_seq + 1; seq <= last_applied_seq + 50; ++seq) {
    trading::TradeEvent trade;
    trade.meta.seq_no = seq;
    trade.exec_qty = 10;
    const bool emitted = standby_gate.ProcessOutput(
        matchcore::ShardOutput{.seq_num = seq, .payload = trade},
        [&](const matchcore::ShardOutput& out) {
          if (const auto* ev = std::get_if<trading::MatchEvent>(&out.payload)) {
            if (oms_fence.Accept(*ev)) {
              if (failover_emitted == 0) {
                first_takeover_time = std::chrono::steady_clock::now();
              }
              ++failover_emitted;
              total_accepted_qty += std::get<trading::TradeEvent>(*ev).exec_qty;
            }
          }
        });
    ASSERT_TRUE(emitted);
  }
  const auto rto_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          first_takeover_time - failover_start)
                          .count();
  std::cout << "[HA_CHAOS] Measured takeover RTO: " << rto_ms << " ms\n";
  EXPECT_LT(rto_ms, 1000);
  EXPECT_EQ(oms_fence.max_seen_epoch(), 2U);
  EXPECT_EQ(failover_emitted, 50U);

  // 场景 2：旧主 SIGSTOP 假死后再 SIGCONT 恢复发出滞后 epoch=1 报文，验证 EpochFence 100% 拦截。
  int zombie_pipe[2]{-1, -1};
  int zombie_ctrl[2]{-1, -1};
  ASSERT_EQ(::pipe(zombie_pipe), 0);
  ASSERT_EQ(::pipe(zombie_ctrl), 0);
  pid_t zombie_pid = ::fork();
  ASSERT_GE(zombie_pid, 0);
  if (zombie_pid == 0) {
    ::close(zombie_pipe[0]);
    ::close(zombie_ctrl[1]);
    // 发出第一批正常 epoch=1 报文。
    for (std::uint64_t i = 0; i < 5; ++i) {
      const WireEnvelope m{.seq_no = 1000 + i, .term_epoch = 1, .qty = 7, .is_feed = 0};
      const WireEnvelope f{.seq_no = 2000 + i, .term_epoch = 1, .qty = 7, .is_feed = 1};
      static_cast<void>(WriteAll(zombie_pipe[1], &m, sizeof(m)));
      static_cast<void>(WriteAll(zombie_pipe[1], &f, sizeof(f)));
    }
    // 等待父进程 SIGSTOP -> SIGCONT 唤醒后模拟滞后僵尸报文。
    char go = 0;
    static_cast<void>(ReadExact(zombie_ctrl[0], &go, 1, 5000));
    for (std::uint64_t i = 0; i < 20; ++i) {
      const WireEnvelope stale_m{.seq_no = 1100 + i, .term_epoch = 1, .qty = 999, .is_feed = 0};
      const WireEnvelope stale_f{.seq_no = 2100 + i, .term_epoch = 1, .qty = 999, .is_feed = 1};
      static_cast<void>(WriteAll(zombie_pipe[1], &stale_m, sizeof(stale_m)));
      static_cast<void>(WriteAll(zombie_pipe[1], &stale_f, sizeof(stale_f)));
    }
    ::close(zombie_pipe[1]);
    ::close(zombie_ctrl[0]);
    ::_exit(0);
  }
  ::close(zombie_pipe[1]);
  ::close(zombie_ctrl[0]);

  oms_fence.Reset(1);
  feed_fence.Reset(1);
  std::int64_t pre_zombie_qty = 0;
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(ReadExact(zombie_pipe[0], &env, sizeof(env), 2000));
    if (env.is_feed == 0) {
      trading::TradeEvent trade;
      trade.meta.term_epoch = env.term_epoch;
      ASSERT_TRUE(oms_fence.Accept(trading::MatchEvent{trade}));
      pre_zombie_qty += env.qty;
    } else {
      trading::MarketFeedFrame frame;
      frame.meta.term_epoch = env.term_epoch;
      ASSERT_TRUE(feed_fence.Accept(frame));
    }
  }

  // 注入 SIGSTOP 冻结旧主，备机以 epoch=2 推进下游 EpochFence。
  ASSERT_EQ(::kill(zombie_pid, SIGSTOP), 0);
  trading::TradeEvent new_leader_trade;
  new_leader_trade.meta.term_epoch = 2;
  trading::MarketFeedFrame new_leader_frame;
  new_leader_frame.meta.term_epoch = 2;
  ASSERT_TRUE(oms_fence.Accept(trading::MatchEvent{new_leader_trade}));
  ASSERT_TRUE(feed_fence.Accept(new_leader_frame));

  // SIGCONT 唤醒旧主并放行滞后僵尸报文。
  ASSERT_EQ(::kill(zombie_pid, SIGCONT), 0);
  const char go = 1;
  ASSERT_TRUE(WriteAll(zombie_ctrl[1], &go, 1));
  ::close(zombie_ctrl[1]);

  std::size_t zombie_leaked = 0;
  std::size_t zombie_blocked = 0;
  std::int64_t final_qty = pre_zombie_qty;
  for (int i = 0; i < 40; ++i) {
    ASSERT_TRUE(ReadExact(zombie_pipe[0], &env, sizeof(env), 3000));
    const bool accepted =
        env.is_feed == 0
            ? oms_fence.AcceptEpoch(env.term_epoch)
            : feed_fence.AcceptEpoch(env.term_epoch);
    if (accepted) {
      ++zombie_leaked;
      final_qty += env.qty;
    } else {
      ++zombie_blocked;
    }
  }
  ::close(zombie_pipe[0]);
  SafeKillAndReap(zombie_pid, SIGTERM);

  EXPECT_EQ(zombie_leaked, 0U);
  EXPECT_EQ(zombie_blocked, 40U);
  EXPECT_EQ(oms_fence.dropped_count(), 20U);
  EXPECT_EQ(feed_fence.dropped_count(), 20U);
  // 资金/数量守恒：旧主假死恢复的 999 异常量 0 泄漏。
  EXPECT_EQ(final_qty, pre_zombie_qty);
  EXPECT_EQ(total_accepted_qty, 100 * 10);
}

}  // namespace
