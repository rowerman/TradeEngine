#include "te/tracing/flight_recorder.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace {

using te::tracing::FlightRecorder;
using te::tracing::RecorderConfig;
using te::tracing::TraceRecord;

std::atomic<std::uint64_t> accepted{0};
std::atomic<std::uint64_t> emitted{0};

}  // namespace

int main() {
  RecorderConfig config;
  config.reorder_window_ns = 0;
  config.idle_grace_ns = 0;
  config.poll_interval_us = 25;
  config.max_drain_per_buffer = 64;
  config.warm_up_clock = false;

  if (!FlightRecorder::Instance().Start(
          [](const TraceRecord&) {
            emitted.fetch_add(1, std::memory_order_relaxed);
          },
          config)) {
    std::fprintf(stderr, "the unjoined-exit test could not start\n");
    return 1;
  }

  std::thread([] {
    for (;;) {
      TraceRecord record{};
      if (FlightRecorder::Instance().Emit(record)) {
        accepted.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }).detach();

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((accepted.load(std::memory_order_acquire) < 32 ||
          emitted.load(std::memory_order_acquire) == 0) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  if (accepted.load(std::memory_order_acquire) < 32 ||
      emitted.load(std::memory_order_acquire) == 0) {
    std::fprintf(stderr, "the detached producer did not make progress\n");
    return 1;
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  return 0;
}
