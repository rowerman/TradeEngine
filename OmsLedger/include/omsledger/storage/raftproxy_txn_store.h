#pragma once

#include <string>
#include <vector>

namespace oms {

enum class LedgerScanStatus {
  kOk,
  kRetryable,
  kStorageError,
  kCorruptLedger,
};

struct LedgerStoredEntry {
  std::string key;
  std::string value;
};

struct LedgerScanResult {
  LedgerScanStatus status{LedgerScanStatus::kStorageError};
  std::vector<LedgerStoredEntry> entries;
  std::string message;
};

}  // namespace oms
