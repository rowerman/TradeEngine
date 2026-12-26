#include "te/tracing/attribution.h"
#include "te/tracing/config.h"
#include "te/tracing/context.h"
#include "te/tracing/flight_recorder.h"
#include "te/tracing/id_generator.h"
#include "te/tracing/span.h"
#include "te/tracing/types.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

static_assert(__cplusplus == 201703L,
              "F4.2 integration test must compile as C++17");
static_assert(te::tracing::kTraceContextSerializedSize == 24,
              "F4.2 requires the 24-byte TraceContext wire contract");

namespace {

#if TE_TRACING_ENABLED

using te::tracing::ExtractNodeId;
using te::tracing::FlightRecorder;
using te::tracing::IsTraceContextSampled;
using te::tracing::IsTraceContextValid;
using te::tracing::kTraceContextFlagSampled;
using te::tracing::kTraceContextSerializedSize;
using te::tracing::RecorderConfig;
using te::tracing::RecorderStats;
using te::tracing::ReconstructedSpan;
using te::tracing::ReconstructedTrace;
using te::tracing::ScopedSpan;
using te::tracing::SegmentAttribution;
using te::tracing::SegmentAttributionResult;
using te::tracing::SpanId;
using te::tracing::TraceContext;
using te::tracing::TraceId;
using te::tracing::TraceIdGenerator;
using te::tracing::TraceRecord;

constexpr std::uint16_t kProxyNodeId = 0x00A1u;
constexpr std::uint16_t kKvNodeId = 0x00B2u;
static_assert(kProxyNodeId != kKvNodeId,
              "RaftProxy and RaftKV must use distinct node IDs");

constexpr std::uint8_t kProxyModuleId = 1;
constexpr std::uint8_t kKvModuleId = 2;
constexpr std::uint16_t kProxyClientEventId = 1;
constexpr std::uint16_t kKvServerEventId = 2;
constexpr std::uint16_t kKvClientEventId = 3;
constexpr std::uint16_t kProxyServerEventId = 4;

constexpr std::size_t kRpcCount = 1'200;
constexpr std::size_t kPacingBatchSize = 200;
constexpr std::size_t kExpectedRecordsPerNode = kRpcCount * 4;
constexpr std::size_t kExpectedTraceCount = kRpcCount * 2;
constexpr std::size_t kExpectedTotalRecords = kExpectedRecordsPerNode * 2;
constexpr std::size_t kExpectedPairedSpans = kExpectedTraceCount * 2;
constexpr std::size_t kMaxReportRecords = kExpectedRecordsPerNode * 2;

using WireFrame = std::array<std::uint8_t, kTraceContextSerializedSize>;

struct ChildReport {
  std::uint64_t record_count;
  std::uint64_t trace_ids_originated;
  std::uint64_t requests_sent;
  std::uint64_t responses_received;
  std::uint64_t server_spans_created;
  std::int32_t status;
  std::uint32_t reserved;
};

static_assert(std::is_trivially_copyable<ChildReport>::value,
              "ChildReport must be trivially copyable");
static_assert(sizeof(ChildReport) == 48,
              "ChildReport layout changed across processes");

struct PipeEnds {
  int read_fd = -1;
  int write_fd = -1;
};

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

void CloseFd(int& fd) noexcept {
  if (fd >= 0) {
    static_cast<void>(::close(fd));
    fd = -1;
  }
}

bool OpenPipe(PipeEnds& pipe_ends) {
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) {
    return Check(false, "F4.2 could not create a process pipe");
  }
  pipe_ends.read_fd = fds[0];
  pipe_ends.write_fd = fds[1];
  return true;
}

void ClosePipe(PipeEnds& pipe_ends) noexcept {
  CloseFd(pipe_ends.read_fd);
  CloseFd(pipe_ends.write_fd);
}

bool WriteAll(int fd, const void* data, std::size_t size) noexcept {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t written =
        ::write(fd, bytes + offset, size - offset);
    if (written > 0) {
      offset += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool ReadAll(int fd, void* data, std::size_t size) noexcept {
  auto* bytes = static_cast<std::uint8_t*>(data);
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t received =
        ::read(fd, bytes + offset, size - offset);
    if (received > 0) {
      offset += static_cast<std::size_t>(received);
      continue;
    }
    if (received < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool SendContext(int fd, const TraceContext& context) noexcept {
  WireFrame frame{};
  if (!te::tracing::Serialize(context, frame)) {
    return false;
  }
  return WriteAll(fd, frame.data(), frame.size());
}

bool ReceiveContext(int fd, TraceContext& context) noexcept {
  WireFrame frame{};
  if (!ReadAll(fd, frame.data(), frame.size())) {
    return false;
  }
  return te::tracing::Deserialize(frame, context);
}

bool StartCollector(FlightRecorder& recorder,
                    std::vector<TraceRecord>& records) {
  records.reserve(kExpectedRecordsPerNode);
  RecorderConfig config;
  config.reorder_window_ns = 0;
  config.idle_grace_ns = 0;
  config.poll_interval_us = 20;
  config.max_drain_per_buffer = 4096;
  config.warm_up_clock = false;
  return recorder.Start(
      [&records](const TraceRecord& record) {
        records.push_back(record);
      },
      config);
}

bool WaitForEmitted(FlightRecorder& recorder, std::uint64_t expected) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (recorder.Stats().emitted_count < expected) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return Check(false,
                   "F4.2 FlightRecorder did not drain a pacing batch");
    }
    std::this_thread::sleep_for(std::chrono::microseconds(20));
  }
  return true;
}

bool ValidateIncomingRequest(const TraceContext& context,
                             std::uint16_t expected_client_node) {
  return Check(
      IsTraceContextValid(context) && IsTraceContextSampled(context) &&
          context.flags == kTraceContextFlagSampled &&
          context.parent_span_id != 0 &&
          ExtractNodeId(context.trace_id) == expected_client_node &&
          ExtractNodeId(context.parent_span_id) ==
              expected_client_node,
      "F4.2 incoming RPC TraceContext did not preserve client identity");
}

bool ValidateResponse(const TraceContext& response,
                      TraceId expected_trace_id,
                      std::uint16_t expected_server_node) {
  return Check(
      IsTraceContextValid(response) && IsTraceContextSampled(response) &&
          response.flags == kTraceContextFlagSampled &&
          response.trace_id == expected_trace_id &&
          response.parent_span_id != 0 &&
          ExtractNodeId(response.parent_span_id) ==
              expected_server_node,
      "F4.2 RPC response TraceContext did not carry the server span");
}

bool FinishCollector(FlightRecorder& recorder,
                     std::vector<TraceRecord>& records,
                     ChildReport& report) {
  if (!Check(recorder.StopAndFlush(),
             "F4.2 child FlightRecorder could not stop and flush")) {
    return false;
  }
  const RecorderStats stats = recorder.Stats();
  report.record_count = records.size();
  if (!Check(records.size() == kExpectedRecordsPerNode,
             "F4.2 child FlightRecorder emitted an unexpected record "
             "count")) {
    return false;
  }
  return Check(stats.emitted_count == kExpectedRecordsPerNode &&
                   stats.dropped_count == 0 &&
                   stats.buffered_count == 0 && !stats.running,
               "F4.2 child FlightRecorder dropped or buffered records");
}

bool WriteChildOutput(int report_fd,
                      const ChildReport& report,
                      const std::vector<TraceRecord>& records) noexcept {
  return WriteAll(report_fd, &report, sizeof(report)) &&
         WriteAll(report_fd,
                  records.data(),
                  records.size() * sizeof(TraceRecord));
}

bool RunProxyChild(int to_kv_fd,
                   int from_kv_fd,
                   int report_fd) {
  te::tracing::InitNodeId(kProxyNodeId);
  if (!Check(te::tracing::NodeId() == kProxyNodeId,
             "F4.2 RaftProxy child did not initialize its node ID")) {
    return false;
  }

  FlightRecorder recorder;
  std::vector<TraceRecord> records;
  if (!Check(StartCollector(recorder, records),
             "F4.2 RaftProxy child could not start FlightRecorder")) {
    return false;
  }
  ChildReport report{};

  for (std::size_t index = 0; index < kRpcCount; ++index) {
    const TraceId trace_id = TraceIdGenerator::NextTraceId();
    ++report.trace_ids_originated;
    if (!Check(trace_id != 0 &&
                   ExtractNodeId(trace_id) == kProxyNodeId,
               "F4.2 RaftProxy generated a trace ID with the wrong node")) {
      return false;
    }

    {
      ScopedSpan client_span(trace_id,
                             0,
                             kProxyClientEventId,
                             kProxyModuleId,
                             index + 1,
                             0,
                             recorder);
      if (!Check(client_span.is_active() &&
                     ExtractNodeId(client_span.span_id()) ==
                         kProxyNodeId,
                 "F4.2 RaftProxy pre-send span was not active on node A")) {
        return false;
      }

      const SpanId pre_send_span_id = client_span.span_id();
      const TraceContext outgoing{
          trace_id,
          pre_send_span_id,
          kTraceContextFlagSampled};
      if (!Check(SendContext(to_kv_fd, outgoing),
                 "F4.2 RaftProxy failed to send a 24-byte request frame")) {
        return false;
      }
      ++report.requests_sent;

      TraceContext response{};
      if (!Check(ReceiveContext(from_kv_fd, response),
                 "F4.2 RaftProxy failed to receive a 24-byte response")) {
        return false;
      }
      ++report.responses_received;
      if (!ValidateResponse(response, trace_id, kKvNodeId)) {
        return false;
      }
    }

    if ((index + 1) % kPacingBatchSize == 0 &&
        !WaitForEmitted(
            recorder,
            static_cast<std::uint64_t>((index + 1) * 2))) {
      return false;
    }
  }

  for (std::size_t index = 0; index < kRpcCount; ++index) {
    TraceContext request{};
    if (!Check(ReceiveContext(from_kv_fd, request),
               "F4.2 RaftProxy failed to receive a KV-originated request")) {
      return false;
    }
    if (!ValidateIncomingRequest(request, kKvNodeId)) {
      return false;
    }

    SpanId server_span_id = 0;
    {
      ScopedSpan server_span(request.trace_id,
                             request.parent_span_id,
                             kProxyServerEventId,
                             kProxyModuleId,
                             index + 1,
                             0,
                             recorder);
      if (!Check(server_span.is_active() &&
                     ExtractNodeId(server_span.span_id()) ==
                         kProxyNodeId,
                 "F4.2 RaftProxy server span was not created on node A")) {
        return false;
      }
      server_span_id = server_span.span_id();
      ++report.server_spans_created;
    }

    const TraceContext response{
        request.trace_id,
        server_span_id,
        request.flags};
    if (!Check(SendContext(to_kv_fd, response),
               "F4.2 RaftProxy failed to send a reverse RPC response")) {
      return false;
    }

    if ((index + 1) % kPacingBatchSize == 0 &&
        !WaitForEmitted(
            recorder,
            static_cast<std::uint64_t>((kRpcCount + index + 1) * 2))) {
      return false;
    }
  }

  if (!FinishCollector(recorder, records, report)) {
    return false;
  }
  return Check(WriteChildOutput(report_fd, report, records),
               "F4.2 RaftProxy failed to report records to the parent");
}

bool RunKvChild(int from_proxy_fd,
                int to_proxy_fd,
                int report_fd) {
  te::tracing::InitNodeId(kKvNodeId);
  if (!Check(te::tracing::NodeId() == kKvNodeId,
             "F4.2 RaftKV child did not initialize its node ID")) {
    return false;
  }

  FlightRecorder recorder;
  std::vector<TraceRecord> records;
  if (!Check(StartCollector(recorder, records),
             "F4.2 RaftKV child could not start FlightRecorder")) {
    return false;
  }
  ChildReport report{};

  for (std::size_t index = 0; index < kRpcCount; ++index) {
    TraceContext request{};
    if (!Check(ReceiveContext(from_proxy_fd, request),
               "F4.2 RaftKV failed to receive a Proxy-originated request")) {
      return false;
    }
    if (!ValidateIncomingRequest(request, kProxyNodeId)) {
      return false;
    }

    SpanId server_span_id = 0;
    {
      ScopedSpan server_span(request.trace_id,
                             request.parent_span_id,
                             kKvServerEventId,
                             kKvModuleId,
                             index + 1,
                             0,
                             recorder);
      if (!Check(server_span.is_active() &&
                     ExtractNodeId(server_span.span_id()) ==
                         kKvNodeId,
                 "F4.2 RaftKV server span was not created on node B")) {
        return false;
      }
      server_span_id = server_span.span_id();
      ++report.server_spans_created;
    }

    const TraceContext response{
        request.trace_id,
        server_span_id,
        request.flags};
    if (!Check(SendContext(to_proxy_fd, response),
               "F4.2 RaftKV failed to send a forward RPC response")) {
      return false;
    }

    if ((index + 1) % kPacingBatchSize == 0 &&
        !WaitForEmitted(
            recorder,
            static_cast<std::uint64_t>((index + 1) * 2))) {
      return false;
    }
  }

  for (std::size_t index = 0; index < kRpcCount; ++index) {
    const TraceId trace_id = TraceIdGenerator::NextTraceId();
    ++report.trace_ids_originated;
    if (!Check(trace_id != 0 &&
                   ExtractNodeId(trace_id) == kKvNodeId,
               "F4.2 RaftKV generated a trace ID with the wrong node")) {
      return false;
    }

    {
      ScopedSpan client_span(trace_id,
                             0,
                             kKvClientEventId,
                             kKvModuleId,
                             index + 1,
                             0,
                             recorder);
      if (!Check(client_span.is_active() &&
                     ExtractNodeId(client_span.span_id()) ==
                         kKvNodeId,
                 "F4.2 RaftKV callback span was not created on node B")) {
        return false;
      }

      const TraceContext outgoing{
          trace_id,
          client_span.span_id(),
          kTraceContextFlagSampled};
      if (!Check(SendContext(to_proxy_fd, outgoing),
                 "F4.2 RaftKV failed to send a 24-byte callback request")) {
        return false;
      }
      ++report.requests_sent;

      TraceContext response{};
      if (!Check(ReceiveContext(from_proxy_fd, response),
                 "F4.2 RaftKV failed to receive a callback response")) {
        return false;
      }
      ++report.responses_received;
      if (!ValidateResponse(response, trace_id, kProxyNodeId)) {
        return false;
      }
    }

    if ((index + 1) % kPacingBatchSize == 0 &&
        !WaitForEmitted(
            recorder,
            static_cast<std::uint64_t>((kRpcCount + index + 1) * 2))) {
      return false;
    }
  }

  if (!FinishCollector(recorder, records, report)) {
    return false;
  }
  return Check(WriteChildOutput(report_fd, report, records),
               "F4.2 RaftKV failed to report records to the parent");
}

bool ReadChildOutput(int report_fd,
                     ChildReport& report,
                     std::vector<TraceRecord>& records) {
  if (!Check(ReadAll(report_fd, &report, sizeof(report)),
             "F4.2 parent could not read a child report header")) {
    return false;
  }
  if (!Check(report.status == 0 &&
                 report.record_count <= kMaxReportRecords,
             "F4.2 child reported an invalid status or record count")) {
    return false;
  }

  records.resize(static_cast<std::size_t>(report.record_count));
  if (records.empty()) {
    return Check(false, "F4.2 child reported no trace records");
  }
  return Check(
      ReadAll(report_fd,
              records.data(),
              records.size() * sizeof(TraceRecord)),
      "F4.2 parent could not read child trace records");
}

bool ValidateChildReport(const ChildReport& report,
                         const char* message) {
  return Check(
      report.record_count == kExpectedRecordsPerNode &&
          report.trace_ids_originated == kRpcCount &&
          report.requests_sent == kRpcCount &&
          report.responses_received == kRpcCount &&
          report.server_spans_created == kRpcCount,
      message);
}

bool WaitForChild(pid_t child, const char* message) {
  int status = 0;
  pid_t waited = 0;
  do {
    waited = ::waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  return Check(waited == child && WIFEXITED(status) &&
                   WEXITSTATUS(status) == 0,
               message);
}

bool RunDualProcessRpc(std::vector<TraceRecord>& proxy_records,
                       std::vector<TraceRecord>& kv_records) {
  PipeEnds to_kv;
  PipeEnds from_kv;
  PipeEnds proxy_report;
  PipeEnds kv_report;
  if (!OpenPipe(to_kv) || !OpenPipe(from_kv) ||
      !OpenPipe(proxy_report) || !OpenPipe(kv_report)) {
    ClosePipe(to_kv);
    ClosePipe(from_kv);
    ClosePipe(proxy_report);
    ClosePipe(kv_report);
    return false;
  }

  const pid_t proxy_pid = ::fork();
  if (proxy_pid < 0) {
    ClosePipe(to_kv);
    ClosePipe(from_kv);
    ClosePipe(proxy_report);
    ClosePipe(kv_report);
    return Check(false, "F4.2 could not fork RaftProxy");
  }
  if (proxy_pid == 0) {
    CloseFd(to_kv.read_fd);
    CloseFd(from_kv.write_fd);
    CloseFd(proxy_report.read_fd);
    ClosePipe(kv_report);
    const int status =
        RunProxyChild(to_kv.write_fd,
                      from_kv.read_fd,
                      proxy_report.write_fd)
            ? 0
            : 1;
    CloseFd(to_kv.write_fd);
    CloseFd(from_kv.read_fd);
    CloseFd(proxy_report.write_fd);
    std::exit(status);
  }

  const pid_t kv_pid = ::fork();
  if (kv_pid < 0) {
    ClosePipe(to_kv);
    ClosePipe(from_kv);
    ClosePipe(proxy_report);
    ClosePipe(kv_report);
    static_cast<void>(::kill(proxy_pid, SIGTERM));
    static_cast<void>(WaitForChild(proxy_pid,
                                   "F4.2 failed to reap RaftProxy"));
    return Check(false, "F4.2 could not fork RaftKV");
  }
  if (kv_pid == 0) {
    CloseFd(to_kv.write_fd);
    CloseFd(from_kv.read_fd);
    ClosePipe(proxy_report);
    CloseFd(kv_report.read_fd);
    const int status =
        RunKvChild(to_kv.read_fd,
                   from_kv.write_fd,
                   kv_report.write_fd)
            ? 0
            : 1;
    CloseFd(to_kv.read_fd);
    CloseFd(from_kv.write_fd);
    CloseFd(kv_report.write_fd);
    std::exit(status);
  }

  ClosePipe(to_kv);
  ClosePipe(from_kv);
  CloseFd(proxy_report.write_fd);
  CloseFd(kv_report.write_fd);

  ChildReport proxy_child_report{};
  ChildReport kv_child_report{};
  bool ok = ReadChildOutput(proxy_report.read_fd,
                            proxy_child_report,
                            proxy_records);
  CloseFd(proxy_report.read_fd);
  ok = ReadChildOutput(kv_report.read_fd,
                       kv_child_report,
                       kv_records) &&
       ok;
  CloseFd(kv_report.read_fd);

  ok = ValidateChildReport(
           proxy_child_report,
           "F4.2 RaftProxy child report did not match the RPC workload") &&
       ok;
  ok = ValidateChildReport(
           kv_child_report,
           "F4.2 RaftKV child report did not match the RPC workload") &&
       ok;
  ok = WaitForChild(proxy_pid,
                    "F4.2 RaftProxy child exited unsuccessfully") &&
       ok;
  ok = WaitForChild(kv_pid,
                    "F4.2 RaftKV child exited unsuccessfully") &&
       ok;
  return ok;
}

bool ValidateTraceTree(const ReconstructedTrace& trace,
                       std::size_t& proxy_originated,
                       std::size_t& kv_originated) {
  if (!Check(trace.spans.size() == 2 &&
                 !trace.root_span_ids.empty(),
             "F4.2 reconstructed trace did not contain one client and one "
             "server span")) {
    return false;
  }

  const ReconstructedSpan* proxy_span = nullptr;
  const ReconstructedSpan* kv_span = nullptr;
  for (const ReconstructedSpan& span : trace.spans) {
    if (span.module_id == kProxyModuleId && proxy_span == nullptr) {
      proxy_span = &span;
    } else if (span.module_id == kKvModuleId && kv_span == nullptr) {
      kv_span = &span;
    } else {
      return Check(false,
                   "F4.2 reconstructed trace had unexpected modules");
    }
  }
  if (!Check(proxy_span != nullptr && kv_span != nullptr,
             "F4.2 reconstructed trace missed a node span")) {
    return false;
  }

  const ReconstructedSpan* root = nullptr;
  const ReconstructedSpan* server_span = nullptr;
  std::uint16_t origin_node = 0;
  std::uint16_t server_node = 0;
  if (ExtractNodeId(trace.trace_id) == kProxyNodeId &&
      proxy_span->event_id == kProxyClientEventId &&
      kv_span->event_id == kKvServerEventId) {
    root = proxy_span;
    server_span = kv_span;
    origin_node = kProxyNodeId;
    server_node = kKvNodeId;
    ++proxy_originated;
  } else if (ExtractNodeId(trace.trace_id) == kKvNodeId &&
             kv_span->event_id == kKvClientEventId &&
             proxy_span->event_id == kProxyServerEventId) {
    root = kv_span;
    server_span = proxy_span;
    origin_node = kKvNodeId;
    server_node = kProxyNodeId;
    ++kv_originated;
  } else {
    return Check(false,
                 "F4.2 trace origin did not match its client and server "
                 "events");
  }

  return Check(
      root->trace_id == trace.trace_id &&
          server_span->trace_id == trace.trace_id &&
          root->parent_span_id == 0 && !root->parent_linked &&
          server_span->parent_span_id == root->span_id &&
          server_span->parent_linked &&
          ExtractNodeId(root->span_id) == origin_node &&
          ExtractNodeId(server_span->span_id) == server_node &&
          trace.root_span_ids.size() == 1 &&
          trace.root_span_ids[0] == root->span_id &&
          root->child_span_ids.size() == 1 &&
          root->child_span_ids[0] == server_span->span_id &&
          server_span->child_span_ids.empty(),
      "F4.2 client-server span linkage or node ID bit isolation failed");
}

bool VerifyCombinedRecords(
    const std::vector<TraceRecord>& proxy_records,
    const std::vector<TraceRecord>& kv_records) {
  const std::size_t combined_size =
      proxy_records.size() + kv_records.size();
  if (!Check(combined_size == kExpectedTotalRecords,
             "F4.2 child record totals did not match the combined RPC "
             "workload")) {
    return false;
  }

  std::vector<TraceRecord> combined;
  combined.reserve(combined_size);
  combined.insert(
      combined.end(), proxy_records.begin(), proxy_records.end());
  combined.insert(
      combined.end(), kv_records.begin(), kv_records.end());

  std::vector<TraceId> unique_trace_ids;
  for (const TraceRecord& record : combined) {
    unique_trace_ids.push_back(record.trace_id);
  }
  std::sort(unique_trace_ids.begin(), unique_trace_ids.end());
  const auto unique_end =
      std::unique(unique_trace_ids.begin(), unique_trace_ids.end());
  unique_trace_ids.erase(unique_end, unique_trace_ids.end());

  std::size_t proxy_id_count = 0;
  std::size_t kv_id_count = 0;
  for (const TraceId trace_id : unique_trace_ids) {
    if (trace_id == 0) {
      return Check(false,
                   "F4.2 combined traces contained a zero trace_id");
    }
    if (ExtractNodeId(trace_id) == kProxyNodeId) {
      ++proxy_id_count;
    } else if (ExtractNodeId(trace_id) == kKvNodeId) {
      ++kv_id_count;
    } else {
      return Check(false,
                   "F4.2 combined trace_id had an unexpected node ID");
    }
  }
  bool ok = Check(
      proxy_id_count == kRpcCount && kv_id_count == kRpcCount &&
          unique_trace_ids.size() == kExpectedTraceCount,
      "F4.2 proxy-originated and KV-originated trace_ids collided or "
      "carried the wrong node bits");

  const SegmentAttributionResult result =
      SegmentAttribution::Analyze(combined);
  ok = Check(result.complete_traces == kExpectedTraceCount &&
                 result.incomplete_traces == 0 &&
                 result.instant_events == 0 &&
                 result.paired_spans == kExpectedPairedSpans &&
                 result.complete_trace_trees.size() ==
                     kExpectedTraceCount,
             "F4.2 SegmentAttribution did not reconstruct every complete "
             "client-server trace") &&
       ok;

  std::size_t proxy_originated = 0;
  std::size_t kv_originated = 0;
  bool trees_ok = result.complete_trace_trees.size() ==
                  kExpectedTraceCount;
  for (const ReconstructedTrace& trace :
       result.complete_trace_trees) {
    if (!ValidateTraceTree(trace, proxy_originated, kv_originated)) {
      trees_ok = false;
      break;
    }
  }
  ok = Check(trees_ok && proxy_originated == kRpcCount &&
                 kv_originated == kRpcCount,
             "F4.2 one or more reconstructed client-server trees had broken "
             "parent linkage") &&
       ok;
  return ok;
}

#endif

}  // namespace

int main() {
#if TE_TRACING_ENABLED
  std::vector<TraceRecord> proxy_records;
  std::vector<TraceRecord> kv_records;
  if (!RunDualProcessRpc(proxy_records, kv_records) ||
      !VerifyCombinedRecords(proxy_records, kv_records)) {
    std::fprintf(stderr, "F4.2 cross-process RPC trace test failed\n");
    return 1;
  }
  return 0;
#else
  static_assert(TE_TRACING_ENABLED == 0,
                "F4.2 disabled build must define TE_TRACING_ENABLED=0");
  return 0;
#endif
}
