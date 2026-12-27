#include "margin/snapshot.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace margin {
namespace {

constexpr std::array<std::uint8_t, 8> kMagic{'M', 'G', 'C', 'L',
                                             'S', 'N', 'A', 'P'};
constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

constexpr std::size_t kCashRecordSize = 8 + 8;
constexpr std::size_t kPositionRecordSize = 8 + 4 + 1 + 8 + 8 + 8;
constexpr std::size_t kInsuranceRecordSize = 4 + 8;

[[nodiscard]] std::uint64_t Fnv1a64(const std::uint8_t* data,
                                    std::size_t size) noexcept {
  std::uint64_t hash = kFnvOffsetBasis;
  for (std::size_t i = 0; i < size; ++i) {
    hash ^= static_cast<std::uint64_t>(data[i]);
    hash *= kFnvPrime;
  }
  return hash;
}

void AppendU8(std::vector<std::uint8_t>& out, std::uint8_t value) {
  out.push_back(value);
}

void AppendU32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  for (unsigned shift = 0; shift < 32; shift += 8) {
    out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
  }
}

void AppendU64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  for (unsigned shift = 0; shift < 64; shift += 8) {
    out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
  }
}

void AppendI64(std::vector<std::uint8_t>& out, std::int64_t value) {
  AppendU64(out, std::bit_cast<std::uint64_t>(value));
}

void AppendInt128(std::vector<std::uint8_t>& out, Int128 value) {
  const UInt128 unsigned_value = static_cast<UInt128>(value);
  AppendU64(out, static_cast<std::uint64_t>(unsigned_value));
  AppendU64(out, static_cast<std::uint64_t>(unsigned_value >> 64));
}

[[nodiscard]] std::uint32_t ReadLeU32(const std::uint8_t* data) noexcept {
  std::uint32_t value = 0;
  for (unsigned i = 0; i < 4; ++i) {
    value |= static_cast<std::uint32_t>(data[i]) << (8 * i);
  }
  return value;
}

[[nodiscard]] std::uint64_t ReadLeU64(const std::uint8_t* data) noexcept {
  std::uint64_t value = 0;
  for (unsigned i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(data[i]) << (8 * i);
  }
  return value;
}

class Reader {
 public:
  Reader(const std::uint8_t* data, std::size_t size) noexcept
      : data_(data), size_(size) {}

  [[nodiscard]] bool ReadU8(std::uint8_t& value) noexcept {
    if (pos_ >= size_) {
      return false;
    }
    value = data_[pos_++];
    return true;
  }

  [[nodiscard]] bool ReadU32(std::uint32_t& value) noexcept {
    if (size_ - pos_ < 4) {
      return false;
    }
    value = ReadLeU32(data_ + pos_);
    pos_ += 4;
    return true;
  }

  [[nodiscard]] bool ReadU64(std::uint64_t& value) noexcept {
    if (size_ - pos_ < 8) {
      return false;
    }
    value = ReadLeU64(data_ + pos_);
    pos_ += 8;
    return true;
  }

  [[nodiscard]] bool ReadI64(std::int64_t& value) noexcept {
    std::uint64_t raw = 0;
    if (!ReadU64(raw)) {
      return false;
    }
    value = std::bit_cast<std::int64_t>(raw);
    return true;
  }

  [[nodiscard]] bool ReadInt128(Int128& value) noexcept {
    std::uint64_t low = 0;
    std::uint64_t high = 0;
    if (!ReadU64(low) || !ReadU64(high)) {
      return false;
    }
    const UInt128 combined =
        (static_cast<UInt128>(high) << 64) | static_cast<UInt128>(low);
    value = std::bit_cast<Int128>(combined);
    return true;
  }

  [[nodiscard]] std::size_t remaining() const noexcept {
    return size_ - pos_;
  }

 private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t pos_{0};
};

}  // namespace

std::vector<std::uint8_t> ClearingSnapshot::Serialize(
    const AccountCashLedger& cash_ledger, const PositionLedger& position_ledger,
    const InsuranceFund& insurance_fund) {
  std::vector<std::pair<AccountId, Amount>> accounts;
  accounts.reserve(cash_ledger.Accounts().size());
  for (const auto& entry : cash_ledger.Accounts()) {
    accounts.push_back(entry);
  }
  std::sort(accounts.begin(), accounts.end(),
            [](const auto& left, const auto& right) noexcept {
              return left.first < right.first;
            });

  std::vector<const Position*> positions;
  positions.reserve(position_ledger.Positions().size());
  for (const auto& entry : position_ledger.Positions()) {
    positions.push_back(&entry.second);
  }
  std::sort(positions.begin(), positions.end(),
            [](const Position* left, const Position* right) noexcept {
              if (left->account_id != right->account_id) {
                return left->account_id < right->account_id;
              }
              return left->symbol_id < right->symbol_id;
            });

  std::vector<std::pair<SymbolId, Qty>> insurance_positions;
  insurance_positions.reserve(insurance_fund.positions().size());
  for (const auto& entry : insurance_fund.positions()) {
    insurance_positions.push_back(entry);
  }
  std::sort(insurance_positions.begin(), insurance_positions.end(),
            [](const auto& left, const auto& right) noexcept {
              return left.first < right.first;
            });

  std::vector<std::uint8_t> payload;
  AppendI64(payload, cash_ledger.fee_pool());
  AppendI64(payload, cash_ledger.interest_pool());
  AppendI64(payload, cash_ledger.dust_pool());
  AppendInt128(payload, cash_ledger.total_deposits());
  AppendInt128(payload, cash_ledger.total_withdrawals());
  AppendU64(payload, static_cast<std::uint64_t>(accounts.size()));
  for (const auto& entry : accounts) {
    AppendU64(payload, entry.first);
    AppendI64(payload, entry.second);
  }

  AppendU64(payload, static_cast<std::uint64_t>(positions.size()));
  for (const Position* position : positions) {
    AppendU64(payload, position->account_id);
    AppendU32(payload, static_cast<std::uint32_t>(position->symbol_id));
    AppendU8(payload, static_cast<std::uint8_t>(position->margin_mode));
    AppendI64(payload, position->signed_qty);
    AppendI64(payload, position->entry_price);
    AppendI64(payload, position->isolated_margin);
  }

  AppendI64(payload, insurance_fund.wallet_balance());
  AppendInt128(payload, insurance_fund.total_injected());
  AppendInt128(payload, insurance_fund.total_payout());
  AppendU64(payload, static_cast<std::uint64_t>(insurance_positions.size()));
  for (const auto& entry : insurance_positions) {
    AppendU32(payload, entry.first);
    AppendI64(payload, entry.second);
  }

  std::vector<std::uint8_t> out;
  out.reserve(kHeaderSize + payload.size() + kChecksumSize);
  out.insert(out.end(), kMagic.begin(), kMagic.end());
  AppendU32(out, kVersion);
  AppendU32(out, 0);
  AppendU64(out, static_cast<std::uint64_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  AppendU64(out, Fnv1a64(out.data(), out.size()));
  return out;
}

SnapshotStatus ClearingSnapshot::Deserialize(
    std::span<const std::uint8_t> bytes, AccountCashLedger& cash_out,
    PositionLedger& positions_out, InsuranceFund& insurance_out) {
  if (bytes.size() < kHeaderSize) {
    return SnapshotStatus::kTruncated;
  }
  const std::uint8_t* data = bytes.data();
  for (std::size_t i = 0; i < kMagic.size(); ++i) {
    if (data[i] != kMagic[i]) {
      return SnapshotStatus::kInvalidMagic;
    }
  }

  const std::uint64_t payload_size = ReadLeU64(data + 16);
  const std::uint64_t max_payload = std::numeric_limits<std::uint64_t>::max() -
                                    kHeaderSize - kChecksumSize;
  if (payload_size > max_payload) {
    return SnapshotStatus::kOverflow;
  }
  const std::uint64_t expected_size =
      kHeaderSize + payload_size + kChecksumSize;
  const std::uint64_t actual_size = static_cast<std::uint64_t>(bytes.size());
  if (actual_size < expected_size) {
    return SnapshotStatus::kTruncated;
  }
  if (actual_size > expected_size) {
    return SnapshotStatus::kSizeMismatch;
  }
  const std::size_t payload_size_sz = static_cast<std::size_t>(payload_size);

  const std::uint64_t computed =
      Fnv1a64(data, kHeaderSize + payload_size_sz);
  const std::uint64_t stored =
      ReadLeU64(data + kHeaderSize + payload_size_sz);
  if (computed != stored) {
    return SnapshotStatus::kChecksumMismatch;
  }
  if (ReadLeU32(data + 8) != kVersion) {
    return SnapshotStatus::kUnsupportedVersion;
  }
  if (ReadLeU32(data + 12) != 0) {
    return SnapshotStatus::kInvalidFlags;
  }

  Reader reader(data + kHeaderSize, payload_size_sz);
  AccountCashLedger fresh_cash;
  PositionLedger fresh_positions;
  InsuranceFund fresh_insurance;

  if (!reader.ReadI64(fresh_cash.fee_pool_) ||
      !reader.ReadI64(fresh_cash.interest_pool_) ||
      !reader.ReadI64(fresh_cash.dust_pool_) ||
      !reader.ReadInt128(fresh_cash.total_deposits_) ||
      !reader.ReadInt128(fresh_cash.total_withdrawals_)) {
    return SnapshotStatus::kCorruptPayload;
  }
  std::uint64_t account_count = 0;
  if (!reader.ReadU64(account_count)) {
    return SnapshotStatus::kCorruptPayload;
  }
  if (fresh_cash.fee_pool_ < 0 || fresh_cash.interest_pool_ < 0 ||
      fresh_cash.total_deposits_ < 0 || fresh_cash.total_withdrawals_ < 0) {
    return SnapshotStatus::kCorruptPayload;
  }
  if (account_count > reader.remaining() / kCashRecordSize) {
    return SnapshotStatus::kCorruptPayload;
  }
  fresh_cash.accounts_.reserve(static_cast<std::size_t>(account_count));
  for (std::uint64_t i = 0; i < account_count; ++i) {
    std::uint64_t account_id = 0;
    Amount balance = 0;
    if (!reader.ReadU64(account_id) || !reader.ReadI64(balance)) {
      return SnapshotStatus::kCorruptPayload;
    }
    if (balance < 0) {
      return SnapshotStatus::kCorruptPayload;
    }
    const auto insert_result =
        fresh_cash.accounts_.emplace(account_id, balance);
    if (!insert_result.second) {
      return SnapshotStatus::kCorruptPayload;
    }
  }

  std::uint64_t position_count = 0;
  if (!reader.ReadU64(position_count)) {
    return SnapshotStatus::kCorruptPayload;
  }
  if (position_count > reader.remaining() / kPositionRecordSize) {
    return SnapshotStatus::kCorruptPayload;
  }
  fresh_positions.positions_.reserve(
      static_cast<std::size_t>(position_count));
  for (std::uint64_t i = 0; i < position_count; ++i) {
    std::uint64_t account_id = 0;
    std::uint32_t symbol_id = 0;
    std::uint8_t mode_raw = 0;
    Qty signed_qty = 0;
    Price entry_price = 0;
    Amount isolated_margin = 0;
    if (!reader.ReadU64(account_id) || !reader.ReadU32(symbol_id) ||
        !reader.ReadU8(mode_raw) || !reader.ReadI64(signed_qty) ||
        !reader.ReadI64(entry_price) || !reader.ReadI64(isolated_margin)) {
      return SnapshotStatus::kCorruptPayload;
    }
    if (mode_raw != static_cast<std::uint8_t>(MarginMode::kIsolated) &&
        mode_raw != static_cast<std::uint8_t>(MarginMode::kCross)) {
      return SnapshotStatus::kCorruptPayload;
    }
    if (signed_qty == 0 || entry_price <= 0 || isolated_margin < 0) {
      return SnapshotStatus::kCorruptPayload;
    }
    if (static_cast<MarginMode>(mode_raw) == MarginMode::kCross &&
        isolated_margin != 0) {
      return SnapshotStatus::kCorruptPayload;
    }
    Position position;
    position.account_id = account_id;
    position.symbol_id = symbol_id;
    position.margin_mode = static_cast<MarginMode>(mode_raw);
    position.signed_qty = signed_qty;
    position.entry_price = entry_price;
    position.isolated_margin = isolated_margin;
    const PositionKey key{account_id, symbol_id};
    const auto insert_result =
        fresh_positions.positions_.emplace(key, position);
    if (!insert_result.second) {
      return SnapshotStatus::kCorruptPayload;
    }
    fresh_positions.symbol_accounts_[symbol_id].insert(account_id);
    fresh_positions.account_symbols_[account_id].insert(symbol_id);
  }

  if (!reader.ReadI64(fresh_insurance.wallet_balance_) ||
      !reader.ReadInt128(fresh_insurance.total_injected_) ||
      !reader.ReadInt128(fresh_insurance.total_payout_)) {
    return SnapshotStatus::kCorruptPayload;
  }
  if (fresh_insurance.wallet_balance_ < 0 ||
      fresh_insurance.total_injected_ < 0 ||
      fresh_insurance.total_payout_ < 0) {
    return SnapshotStatus::kCorruptPayload;
  }
  const Int128 wallet_128 =
      static_cast<Int128>(fresh_insurance.wallet_balance_);
  if (fresh_insurance.total_payout_ > kInt128Max - wallet_128 ||
      wallet_128 + fresh_insurance.total_payout_ !=
          fresh_insurance.total_injected_) {
    return SnapshotStatus::kCorruptPayload;
  }
  std::uint64_t insurance_position_count = 0;
  if (!reader.ReadU64(insurance_position_count)) {
    return SnapshotStatus::kCorruptPayload;
  }
  if (insurance_position_count >
      reader.remaining() / kInsuranceRecordSize) {
    return SnapshotStatus::kCorruptPayload;
  }
  fresh_insurance.positions_.reserve(
      static_cast<std::size_t>(insurance_position_count));
  for (std::uint64_t i = 0; i < insurance_position_count; ++i) {
    std::uint32_t symbol_id = 0;
    Qty qty = 0;
    if (!reader.ReadU32(symbol_id) || !reader.ReadI64(qty)) {
      return SnapshotStatus::kCorruptPayload;
    }
    if (qty == 0) {
      return SnapshotStatus::kCorruptPayload;
    }
    const auto insert_result =
        fresh_insurance.positions_.emplace(symbol_id, qty);
    if (!insert_result.second) {
      return SnapshotStatus::kCorruptPayload;
    }
  }
  if (reader.remaining() != 0) {
    return SnapshotStatus::kCorruptPayload;
  }

  cash_out = std::move(fresh_cash);
  positions_out = std::move(fresh_positions);
  insurance_out = std::move(fresh_insurance);
  return SnapshotStatus::kOk;
}

SnapshotStatus ClearingSnapshot::Deserialize(
    const std::vector<std::uint8_t>& bytes, AccountCashLedger& cash_out,
    PositionLedger& positions_out, InsuranceFund& insurance_out) {
  return Deserialize(std::span<const std::uint8_t>(bytes), cash_out,
                     positions_out, insurance_out);
}

SnapshotStatus ClearingSnapshot::SaveToFile(
    const std::string& path, const AccountCashLedger& cash_ledger,
    const PositionLedger& position_ledger,
    const InsuranceFund& insurance_fund) {
  if (path.empty()) {
    return SnapshotStatus::kIoError;
  }
  const std::vector<std::uint8_t> bytes =
      Serialize(cash_ledger, position_ledger, insurance_fund);
  if (bytes.size() >
      static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max())) {
    return SnapshotStatus::kOverflow;
  }
  std::string tmp_path = path + ".tmp.XXXXXX";
  std::vector<char> tmp_template(tmp_path.begin(), tmp_path.end());
  tmp_template.push_back('\0');
  const int fd = ::mkstemp(tmp_template.data());
  if (fd < 0) {
    return SnapshotStatus::kIoError;
  }
  tmp_path.assign(tmp_template.data());

  bool ok = true;
  std::size_t written = 0;
  while (written < bytes.size()) {
    const ssize_t count = ::write(
        fd, bytes.data() + written, bytes.size() - written);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      ok = false;
      break;
    }
    if (count == 0) {
      ok = false;
      break;
    }
    written += static_cast<std::size_t>(count);
  }
  if (ok && ::fsync(fd) != 0) {
    ok = false;
  }
  if (::close(fd) != 0) {
    ok = false;
  }
  if (ok && ::rename(tmp_path.c_str(), path.c_str()) != 0) {
    ok = false;
  }
  if (!ok) {
    ::unlink(tmp_path.c_str());
    return SnapshotStatus::kIoError;
  }
  return SnapshotStatus::kOk;
}

SnapshotStatus ClearingSnapshot::LoadFromFile(
    const std::string& path, AccountCashLedger& cash_out,
    PositionLedger& positions_out, InsuranceFund& insurance_out) {
  if (path.empty()) {
    return SnapshotStatus::kIoError;
  }
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    return SnapshotStatus::kIoError;
  }
  const std::streampos end_pos = in.tellg();
  if (!in || end_pos < std::streampos(0)) {
    return SnapshotStatus::kIoError;
  }
  const std::streamoff file_size = static_cast<std::streamoff>(end_pos);
  if (file_size >
      static_cast<std::streamoff>(
          std::numeric_limits<std::streamsize>::max())) {
    return SnapshotStatus::kOverflow;
  }
  if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t)) {
    if (static_cast<std::uint64_t>(file_size) >
        std::numeric_limits<std::size_t>::max()) {
      return SnapshotStatus::kOverflow;
    }
  }
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(file_size));
  if (file_size > 0) {
    in.seekg(0, std::ios::beg);
    if (!in) {
      return SnapshotStatus::kIoError;
    }
    in.read(reinterpret_cast<char*>(bytes.data()),
            static_cast<std::streamsize>(file_size));
    if (!in || in.gcount() != static_cast<std::streamsize>(file_size)) {
      return SnapshotStatus::kIoError;
    }
  }
  return Deserialize(bytes, cash_out, positions_out, insurance_out);
}

}  // namespace margin
