#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "margin/cash_ledger.h"
#include "margin/insurance_adl.h"
#include "margin/position_ledger.h"

namespace margin {

enum class [[nodiscard]] SnapshotStatus : std::uint8_t {
  kOk = 0,
  kInvalidMagic,
  kUnsupportedVersion,
  kInvalidFlags,
  kTruncated,
  kSizeMismatch,
  kChecksumMismatch,
  kCorruptPayload,
  kIoError,
  kOverflow,
};

// Binary compact clearing ledger snapshot with checksum-verified restore.
//
// Wire layout (little-endian, explicit field-by-field encoding):
//   Header (24 bytes): magic "MGCLSNAP" (8), version u32, flags u32,
//     payload_size u64 (payload bytes before the trailer checksum).
//   Payload (payload_size bytes): cash ledger, position ledger, insurance
//     fund records, all sorted ascending for deterministic output.
//   Trailer (8 bytes): FNV-1a 64-bit checksum over header + payload.
//
// Deserialize validates framing, size, checksum, and payload invariants in
// temporary ledgers before assigning outputs, so a failed restore leaves the
// caller's ledgers untouched.
class ClearingSnapshot {
 public:
  static constexpr std::uint32_t kVersion = 1;
  static constexpr std::size_t kHeaderSize = 24;
  static constexpr std::size_t kChecksumSize = 8;

  [[nodiscard]] static std::vector<std::uint8_t> Serialize(
      const AccountCashLedger& cash_ledger,
      const PositionLedger& position_ledger,
      const InsuranceFund& insurance_fund);

  [[nodiscard]] static SnapshotStatus Deserialize(
      std::span<const std::uint8_t> bytes, AccountCashLedger& cash_out,
      PositionLedger& positions_out, InsuranceFund& insurance_out);

  [[nodiscard]] static SnapshotStatus Deserialize(
      const std::vector<std::uint8_t>& bytes, AccountCashLedger& cash_out,
      PositionLedger& positions_out, InsuranceFund& insurance_out);

  [[nodiscard]] static SnapshotStatus SaveToFile(
      const std::string& path, const AccountCashLedger& cash_ledger,
      const PositionLedger& position_ledger,
      const InsuranceFund& insurance_fund);

  [[nodiscard]] static SnapshotStatus LoadFromFile(
      const std::string& path, AccountCashLedger& cash_out,
      PositionLedger& positions_out, InsuranceFund& insurance_out);
};

}  // namespace margin
