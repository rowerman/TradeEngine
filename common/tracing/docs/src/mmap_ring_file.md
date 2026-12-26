# MmapRingFile

`src/mmap_ring_file.{h,cc}` provides the process-shared mmap ring used as the
flight-recorder backing store. It defines the 4 KiB file header, 128-byte
seqlock/CRC slot layout, CRC-32C helpers, and `MmapRingFile`.

## Responsibilities

- Create, reopen, and map a fixed-capacity ring file.
- Serialize commits with a single atomic `write_index` and per-slot
  generation protocol.
- Decode the latest window while classifying empty, torn, and corrupt slots.
- Optionally request periodic `msync` and expose explicit synchronous or
  asynchronous flushes.
- Reject malformed or size-mismatched files before mapping them.

## Dependencies

The module uses `te/tracing/types.h` for `TraceRecord` and `RingSlot` and Linux
file, mapping, and synchronization primitives. It is linked into
`te::tracing_core`. It currently has no production caller in this tree;
`tests/mmap_ring_file_test.cc` and
`tests/mmap_crash_recovery_test.cc` exercise it directly.

## Change constraints

- Keep the header layout, slot size, and payload-word atomic access protocol
  compatible with existing ring files.
- Do not reorder the slot write sequence or weaken the generation and CRC
  checks.
- Treat periodic `msync` as best effort so storage flushing cannot fail an
  otherwise successful trace write.
- Preserve exact file-size validation and reject bad headers before `mmap`.
