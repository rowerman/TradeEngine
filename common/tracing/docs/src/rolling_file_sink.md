# RollingFileSink

`src/rolling_file_sink.{h,cc}` provides the optional rolling archive sink for
complete 64-byte `TraceRecord` values. It is an internal tracing component in
`te::tracing::internal`.

## Responsibilities

- Create monotonically numbered `trace_0001.bin` segments with four-digit
  zero-padding and natural expansion beyond 9999.
- Rotate before a write when its size, age window, or total-byte headroom would
  exceed the configured limits.
- Enforce retained file-count and total-byte limits by deleting the oldest
  segments.
- Scan existing segments during `Open()`, preserve the highest index for
  continued numbering, and include existing bytes in quotas.
- Write complete record bytes, retry interrupted and partial writes, and report
  write, flush, rotation, and close failures through boolean return values.

## Callers and dependencies

`RollingFileSink` depends only on the frozen `TraceRecord` contract and POSIX
file APIs. It is linked into `te::tracing_core` but is not wired into
`FlightRecorder` or `MmapRingFile`; a caller may use it as an optional archive
sink. Its only current caller is
`tests/rolling_file_sink_test.cc`.

## Change constraints

- Preserve the single-writer contract. Concurrent getter calls are not
  synchronized with writes.
- Keep segment payloads as raw `TraceRecord` bytes without a file header.
- Check quotas before opening and rotating and reserve record space before the
  next write so neither hard limit can be exceeded.
- Never delete the active segment. Existing archives are never appended to:
  every successful `Open()` starts a new highest-numbered segment.
- Preserve the required open flags, `0600` creation mode, close-on-exec
  behavior, and exact-byte write handling.
