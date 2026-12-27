#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <unistd.h>

#include "margin/clearing_auditor.h"
#include "margin/snapshot.h"

namespace {

using margin::AccountCashLedger;
using margin::AccountId;
using margin::Amount;
using margin::AssetClass;
using margin::ClearingAuditor;
using margin::ClearingAuditReport;
using margin::ClearingSnapshot;
using margin::FillResult;
using margin::InsuranceFund;
using margin::Int128;
using margin::kClearingScale;
using margin::LedgerStatus;
using margin::MarginMode;
using margin::Position;
using margin::PositionLedger;
using margin::PositionStatus;
using margin::Price;
using margin::Qty;
using margin::SnapshotStatus;
using margin::SymbolId;

constexpr Amount S = kClearingScale;
constexpr SymbolId kPerp = 1;
constexpr SymbolId kFutures = 2;
constexpr SymbolId kIsolated = 4;
constexpr SymbolId kEquity = 5;

void Open(PositionLedger& ledger, AccountId account, SymbolId symbol, Qty qty,
          MarginMode mode = MarginMode::kCross, Price entry = 100 * S) {
  const FillResult result = ledger.ApplyFill(account, symbol, qty, entry, S, mode);
  ASSERT_EQ(result.status, PositionStatus::kOk);
}

struct Scenario {
  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  std::unordered_map<SymbolId, AssetClass> asset_classes;
};

struct SmallScenario {
  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
};

SmallScenario MakeSmallScenario() {
  SmallScenario s;
  EXPECT_EQ(s.cash.Deposit(10, 1000 * S), LedgerStatus::kOk);
  EXPECT_EQ(s.cash.Deposit(20, 2000 * S), LedgerStatus::kOk);
  EXPECT_EQ(s.cash.ChargeFee(10, 5 * S), LedgerStatus::kOk);
  Open(s.positions, 10, 1, 5, MarginMode::kCross, 100 * S);
  Open(s.positions, 20, 1, -5, MarginMode::kCross, 100 * S);
  EXPECT_TRUE(s.insurance.Inject(10 * S));
  EXPECT_TRUE(s.insurance.ApplyPositionDelta(1, 4));
  return s;
}

std::vector<std::uint8_t> MakeValidSmallBytes() {
  const SmallScenario s = MakeSmallScenario();
  return ClearingSnapshot::Serialize(s.cash, s.positions, s.insurance);
}

void BuildThousandScenario(Scenario& s) {
  constexpr int kAccounts = 1000;
  for (int i = 1; i <= kAccounts; ++i) {
    const AccountId id = static_cast<AccountId>(i);
    const Amount deposit = static_cast<Amount>((1000 + i % 100) * S);
    ASSERT_EQ(s.cash.Deposit(id, deposit), LedgerStatus::kOk);
    if (i % 4 == 0) {
      ASSERT_EQ(s.cash.Withdraw(id, 10 * S), LedgerStatus::kOk);
    }
    if (i % 5 == 0) {
      ASSERT_EQ(s.cash.ChargeFee(id, static_cast<Amount>(1 + i % 7)),
                LedgerStatus::kOk);
    }
    if (i % 6 == 0) {
      ASSERT_EQ(s.cash.CollectInterest(id, static_cast<Amount>(1 + i % 3)),
                LedgerStatus::kOk);
    }
  }
  ASSERT_EQ(s.cash.ApplyFundingBatch({{1, 5}, {2, -3}}, -2),
            LedgerStatus::kOk);

  Int128 isolated_margin_total = 0;
  for (int i = 1; i <= kAccounts; ++i) {
    const AccountId id = static_cast<AccountId>(i);
    const Price entry = static_cast<Price>((100 + i % 10) * S);
    if (i != kAccounts) {
      const Qty qty = (i % 2 == 0) ? 10 : -10;
      Open(s.positions, id, kPerp, qty, MarginMode::kCross, entry);
    }
    const Qty futures_qty = (i <= 500) ? 5 : -5;
    Open(s.positions, id, kFutures, futures_qty, MarginMode::kCross, entry);
    if (i <= 200) {
      const Qty iso_qty = (i % 2 == 1) ? 3 : -3;
      Open(s.positions, id, kIsolated, iso_qty, MarginMode::kIsolated, entry);
      ASSERT_TRUE(s.positions.SetIsolatedMargin(id, kIsolated, 10 * S));
      isolated_margin_total += static_cast<Int128>(10 * S);
    }
    if (i <= 50) {
      Open(s.positions, id, kEquity, 7, MarginMode::kCross, 20 * S);
    }
  }
  // Add one extra isolated unit so users net +1 on kIsolated; insurance holds
  // -1 to keep the symbol zero-sum.
  Open(s.positions, 201, kIsolated, 1, MarginMode::kIsolated, 100 * S);
  ASSERT_TRUE(s.positions.SetIsolatedMargin(201, kIsolated, 10 * S));
  isolated_margin_total += static_cast<Int128>(10 * S);

  const Amount insurance_injection = 500 * S;
  const Amount deficit = 120 * S;
  ASSERT_TRUE(s.insurance.Inject(insurance_injection));
  Amount covered = 0;
  Amount uncovered = 0;
  ASSERT_TRUE(s.insurance.CoverDeficit(deficit, covered, uncovered));
  ASSERT_EQ(covered, deficit);
  ASSERT_EQ(uncovered, 0);

  // Users net -10 on kPerp; insurance takes over +10.
  ASSERT_TRUE(s.insurance.ApplyPositionDelta(kPerp, 10));
  ASSERT_TRUE(s.insurance.ApplyPositionDelta(kIsolated, -1));

  // Paired-leg adjustments: isolated margins and net insurance wallet (inject
  // minus payout) are carved out of the dust pool so §3.1 conservation holds.
  const Amount dust_adjust =
      -static_cast<Amount>(isolated_margin_total) - insurance_injection +
      deficit;
  ASSERT_EQ(s.cash.AdjustDustPool(dust_adjust), LedgerStatus::kOk);

  s.asset_classes = {
      {kPerp, AssetClass::kPerpetual},
      {kFutures, AssetClass::kFutures},
      {kIsolated, AssetClass::kPerpetual},
      {kEquity, AssetClass::kMarginEquity},
  };
}

void ExpectSameAccountSet(const std::unordered_set<AccountId>& actual,
                          const std::unordered_set<AccountId>& expected) {
  EXPECT_EQ(actual.size(), expected.size());
  for (const AccountId id : expected) {
    EXPECT_EQ(actual.count(id), 1u);
  }
}

void ExpectSameSymbolSet(const std::unordered_set<SymbolId>& actual,
                         const std::unordered_set<SymbolId>& expected) {
  EXPECT_EQ(actual.size(), expected.size());
  for (const SymbolId symbol : expected) {
    EXPECT_EQ(actual.count(symbol), 1u);
  }
}

void ExpectSameState(const Scenario& original, const AccountCashLedger& cash,
                     const PositionLedger& positions,
                     const InsuranceFund& insurance) {
  EXPECT_EQ(cash.account_count(), original.cash.account_count());
  for (const auto& entry : original.cash.Accounts()) {
    EXPECT_TRUE(cash.HasAccount(entry.first));
    EXPECT_EQ(cash.GetWalletBalance(entry.first), entry.second);
  }
  EXPECT_EQ(cash.fee_pool(), original.cash.fee_pool());
  EXPECT_EQ(cash.interest_pool(), original.cash.interest_pool());
  EXPECT_EQ(cash.dust_pool(), original.cash.dust_pool());
  EXPECT_EQ(cash.total_deposits(), original.cash.total_deposits());
  EXPECT_EQ(cash.total_withdrawals(), original.cash.total_withdrawals());

  EXPECT_EQ(positions.position_count(), original.positions.position_count());
  for (const auto& entry : original.positions.Positions()) {
    const Position& expected = entry.second;
    const Position* actual =
        positions.FindPosition(expected.account_id, expected.symbol_id);
    ASSERT_NE(actual, nullptr);
    EXPECT_EQ(actual->account_id, expected.account_id);
    EXPECT_EQ(actual->symbol_id, expected.symbol_id);
    EXPECT_EQ(actual->margin_mode, expected.margin_mode);
    EXPECT_EQ(actual->signed_qty, expected.signed_qty);
    EXPECT_EQ(actual->entry_price, expected.entry_price);
    EXPECT_EQ(actual->isolated_margin, expected.isolated_margin);
  }
  EXPECT_EQ(positions.indexed_symbol_count(),
            original.positions.indexed_symbol_count());
  for (const auto& entry : original.positions.SymbolAccounts()) {
    ExpectSameAccountSet(positions.AffectedAccounts(entry.first),
                         entry.second);
  }
  for (AccountId id = 1; id <= 1000; ++id) {
    ExpectSameSymbolSet(positions.AccountSymbols(id),
                        original.positions.AccountSymbols(id));
  }
  EXPECT_TRUE(positions.AffectedAccounts(123'456).empty());
  EXPECT_TRUE(positions.AccountSymbols(123'456).empty());

  EXPECT_EQ(insurance.wallet_balance(), original.insurance.wallet_balance());
  EXPECT_EQ(insurance.total_injected(), original.insurance.total_injected());
  EXPECT_EQ(insurance.total_payout(), original.insurance.total_payout());
  EXPECT_EQ(insurance.positions().size(), original.insurance.positions().size());
  for (const auto& entry : original.insurance.positions()) {
    EXPECT_EQ(insurance.positions().count(entry.first), 1u);
    EXPECT_EQ(insurance.GetPositionQty(entry.first), entry.second);
  }
}

std::uint64_t Fnv1a64(const std::uint8_t* data, std::size_t size) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (std::size_t i = 0; i < size; ++i) {
    hash ^= static_cast<std::uint64_t>(data[i]);
    hash *= 1099511628211ULL;
  }
  return hash;
}

void WriteLe32(std::vector<std::uint8_t>& bytes, std::size_t offset,
               std::uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) {
    bytes[offset + i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu);
  }
}

void WriteLe64(std::vector<std::uint8_t>& bytes, std::size_t offset,
               std::uint64_t value) {
  for (unsigned i = 0; i < 8; ++i) {
    bytes[offset + i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu);
  }
}

void FixChecksum(std::vector<std::uint8_t>& bytes) {
  const std::size_t checksum_offset = bytes.size() - 8;
  WriteLe64(bytes, checksum_offset,
            Fnv1a64(bytes.data(), checksum_offset));
}

SnapshotStatus DecodeStatus(const std::vector<std::uint8_t>& bytes) {
  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  return ClearingSnapshot::Deserialize(bytes, cash, positions, insurance);
}

struct ScopedFileCleanup {
  std::string path;
  ~ScopedFileCleanup() {
    if (!path.empty()) {
      std::remove(path.c_str());
    }
  }
};

}  // namespace

TEST(SnapshotTest, EmptyLedgersRoundTripAndPassAudit) {
  AccountCashLedger empty_cash;
  PositionLedger empty_positions;
  InsuranceFund empty_insurance;
  const std::vector<std::uint8_t> bytes =
      ClearingSnapshot::Serialize(empty_cash, empty_positions, empty_insurance);
  EXPECT_GT(bytes.size(),
            ClearingSnapshot::kHeaderSize + ClearingSnapshot::kChecksumSize);

  AccountCashLedger cash;
  PositionLedger positions;
  InsuranceFund insurance;
  ASSERT_EQ(cash.Deposit(7, 900 * S), LedgerStatus::kOk);
  Open(positions, 7, 1, 3);
  ASSERT_TRUE(insurance.Inject(10 * S));

  ASSERT_EQ(ClearingSnapshot::Deserialize(
                std::span<const std::uint8_t>(bytes), cash, positions, insurance),
            SnapshotStatus::kOk);
  EXPECT_EQ(cash.account_count(), 0u);
  EXPECT_TRUE(cash.Accounts().empty());
  EXPECT_EQ(cash.fee_pool(), 0);
  EXPECT_EQ(cash.interest_pool(), 0);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.total_deposits(), Int128{0});
  EXPECT_EQ(cash.total_withdrawals(), Int128{0});
  EXPECT_EQ(positions.position_count(), 0u);
  EXPECT_EQ(positions.indexed_symbol_count(), 0u);
  EXPECT_TRUE(positions.SymbolAccounts().empty());
  EXPECT_TRUE(positions.AffectedAccounts(1).empty());
  EXPECT_TRUE(positions.AccountSymbols(7).empty());
  EXPECT_EQ(insurance.wallet_balance(), 0);
  EXPECT_EQ(insurance.total_injected(), Int128{0});
  EXPECT_EQ(insurance.total_payout(), Int128{0});
  EXPECT_TRUE(insurance.positions().empty());

  const ClearingAuditReport report =
      ClearingAuditor::AuditAll(cash, positions, insurance);
  EXPECT_TRUE(report.ok);
  EXPECT_TRUE(report.cash.ok);
  EXPECT_EQ(report.cash.delta, Int128{0});
  EXPECT_TRUE(report.positions.empty());
}

TEST(SnapshotTest, ThousandAccountRoundTripIsDeterministicAndConserves) {
  Scenario original;
  BuildThousandScenario(original);
  ASSERT_EQ(original.cash.account_count(), 1000u);
  ASSERT_EQ(original.positions.position_count(),
            static_cast<std::size_t>(999 + 1000 + 201 + 50));
  ASSERT_EQ(original.insurance.positions().size(), 2u);

  const ClearingAuditReport before_report = ClearingAuditor::AuditAll(
      original.cash, original.positions, original.insurance,
      original.asset_classes);
  ASSERT_TRUE(before_report.ok);
  ASSERT_TRUE(before_report.cash.ok);
  ASSERT_EQ(before_report.cash.delta, Int128{0});

  const std::vector<std::uint8_t> bytes = ClearingSnapshot::Serialize(
      original.cash, original.positions, original.insurance);
  const std::vector<std::uint8_t> bytes_second = ClearingSnapshot::Serialize(
      original.cash, original.positions, original.insurance);
  EXPECT_EQ(bytes, bytes_second);

  AccountCashLedger restored_cash;
  PositionLedger restored_positions;
  InsuranceFund restored_insurance;
  ASSERT_EQ(ClearingSnapshot::Deserialize(bytes, restored_cash,
                                          restored_positions,
                                          restored_insurance),
            SnapshotStatus::kOk);

  ExpectSameState(original, restored_cash, restored_positions,
                  restored_insurance);

  const ClearingAuditReport report = ClearingAuditor::AuditAll(
      restored_cash, restored_positions, restored_insurance,
      original.asset_classes);
  EXPECT_TRUE(report.ok);
  EXPECT_FALSE(report.HasMismatch());
  EXPECT_TRUE(report.cash.ok);
  EXPECT_EQ(report.cash.delta, Int128{0});
  EXPECT_EQ(report.cash.lhs, report.cash.rhs);
  EXPECT_TRUE(report.mismatched_symbols.empty());
  for (const auto& audit : report.positions) {
    EXPECT_TRUE(audit.ok);
    EXPECT_EQ(audit.delta, Int128{0});
  }

  EXPECT_EQ(ClearingSnapshot::Serialize(restored_cash, restored_positions,
                                        restored_insurance),
            bytes);
}

TEST(SnapshotTest, RestoreRebuildsInvertedIndices) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(10, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(20, 1000 * S), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(30, 1000 * S), LedgerStatus::kOk);
  PositionLedger positions;
  Open(positions, 10, 1, 5);
  Open(positions, 20, 1, -5);
  Open(positions, 10, 2, 3, MarginMode::kCross, 50 * S);
  Open(positions, 30, 3, -2, MarginMode::kIsolated, 50 * S);
  ASSERT_TRUE(positions.SetIsolatedMargin(30, 3, 5 * S));
  InsuranceFund insurance;
  ASSERT_TRUE(insurance.Inject(10 * S));

  const std::vector<std::uint8_t> bytes =
      ClearingSnapshot::Serialize(cash, positions, insurance);
  AccountCashLedger restored_cash;
  PositionLedger restored_positions;
  InsuranceFund restored_insurance;
  ASSERT_EQ(ClearingSnapshot::Deserialize(bytes, restored_cash,
                                          restored_positions,
                                          restored_insurance),
            SnapshotStatus::kOk);

  EXPECT_EQ(restored_positions.indexed_symbol_count(), 3u);
  ExpectSameAccountSet(restored_positions.AffectedAccounts(1),
                       std::unordered_set<AccountId>{10, 20});
  ExpectSameAccountSet(restored_positions.AffectedAccounts(2),
                       std::unordered_set<AccountId>{10});
  ExpectSameAccountSet(restored_positions.AffectedAccounts(3),
                       std::unordered_set<AccountId>{30});
  EXPECT_TRUE(restored_positions.AffectedAccounts(99).empty());

  ExpectSameSymbolSet(restored_positions.AccountSymbols(10),
                      std::unordered_set<SymbolId>{1, 2});
  ExpectSameSymbolSet(restored_positions.AccountSymbols(20),
                      std::unordered_set<SymbolId>{1});
  ExpectSameSymbolSet(restored_positions.AccountSymbols(30),
                      std::unordered_set<SymbolId>{3});
  EXPECT_TRUE(restored_positions.AccountSymbols(99).empty());

  EXPECT_EQ(restored_positions.SymbolAccounts().size(), 3u);
  EXPECT_TRUE(restored_positions.FindPosition(10, 1) != nullptr);
  EXPECT_TRUE(restored_positions.FindPosition(10, 2) != nullptr);
  EXPECT_TRUE(restored_positions.FindPosition(20, 1) != nullptr);
  EXPECT_TRUE(restored_positions.FindPosition(30, 3) != nullptr);
  EXPECT_EQ(restored_positions.FindPosition(20, 2), nullptr);
  const Position* isolated = restored_positions.FindPosition(30, 3);
  ASSERT_NE(isolated, nullptr);
  EXPECT_EQ(isolated->margin_mode, MarginMode::kIsolated);
  EXPECT_EQ(isolated->isolated_margin, 5 * S);
}

TEST(SnapshotTest, RejectsInvalidHeaderFields) {
  const std::vector<std::uint8_t> valid = MakeValidSmallBytes();

  {
    std::vector<std::uint8_t> bytes = valid;
    bytes[0] ^= 0x40;
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kInvalidMagic);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe32(bytes, 8, ClearingSnapshot::kVersion + 1);
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kUnsupportedVersion);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe32(bytes, 12, 1);
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kInvalidFlags);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 16, std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kOverflow);
  }
}

TEST(SnapshotTest, RejectsTruncationAndTrailingGarbage) {
  const std::vector<std::uint8_t> valid = MakeValidSmallBytes();

  {
    std::vector<std::uint8_t> bytes = valid;
    bytes.resize(0);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kTruncated);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    bytes.resize(10);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kTruncated);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    bytes.resize(ClearingSnapshot::kHeaderSize - 1);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kTruncated);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    bytes.resize(valid.size() - 12);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kTruncated);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    bytes.resize(valid.size() - 1);  // truncated inside checksum trailer
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kTruncated);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    bytes.push_back(0);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kSizeMismatch);
  }
}

TEST(SnapshotTest, RejectsSingleBitFlips) {
  const std::vector<std::uint8_t> valid = MakeValidSmallBytes();

  {
    std::vector<std::uint8_t> bytes = valid;
    bytes[8] ^= 0x01;  // header version field
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kChecksumMismatch);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    bytes[ClearingSnapshot::kHeaderSize + 5] ^= 0x01;  // payload
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kChecksumMismatch);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    bytes.back() ^= 0x01;  // checksum trailer
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kChecksumMismatch);
  }
}

TEST(SnapshotTest, RejectsCorruptSemanticPayloadWithValidChecksum) {
  const std::vector<std::uint8_t> valid = MakeValidSmallBytes();

  // Payload layout for this 2-account small snapshot:
  // file offset 88: first account_id, 104: second account_id,
  // 128: first position record, 140: first margin_mode, 141: first signed_qty,
  // 165: second position account_id.
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 104, 10);  // duplicate account id 10
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    bytes[140] = 2;  // invalid margin mode
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 141, 0);  // zero signed_qty
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 165, 10);  // duplicate (account_id, symbol_id)
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 157, 1);  // kCross with non-zero isolated_margin
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 149, 0);  // entry_price <= 0
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 24, ~std::uint64_t{0});  // negative fee_pool
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 202, ~std::uint64_t{0});  // negative wallet balance
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 226, 1);  // wallet + total_payout != total_injected
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 254, 0);  // insurance qty == 0
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    SmallScenario two = MakeSmallScenario();
    ASSERT_TRUE(two.insurance.ApplyPositionDelta(2, 3));
    std::vector<std::uint8_t> bytes = ClearingSnapshot::Serialize(
        two.cash, two.positions, two.insurance);
    // Second insurance record (symbol_id 2) starts at file offset 262.
    WriteLe32(bytes, 262, 1);  // duplicate insurance symbol_id
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    const std::size_t payload_size =
        valid.size() - ClearingSnapshot::kHeaderSize -
        ClearingSnapshot::kChecksumSize;
    bytes.insert(bytes.end() - 8, 0);  // trailing byte inside payload
    WriteLe64(bytes, 16, payload_size + 1);
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
  {
    std::vector<std::uint8_t> bytes = valid;
    WriteLe64(bytes, 80, std::numeric_limits<std::uint64_t>::max());
    FixChecksum(bytes);
    EXPECT_EQ(DecodeStatus(bytes), SnapshotStatus::kCorruptPayload);
  }
}

TEST(SnapshotTest, FailedRestoreLeavesTargetsUntouched) {
  AccountCashLedger target_cash;
  ASSERT_EQ(target_cash.Deposit(1, 500 * S), LedgerStatus::kOk);
  PositionLedger target_positions;
  Open(target_positions, 1, 7, 4, MarginMode::kCross, 100 * S);
  InsuranceFund target_insurance;
  ASSERT_TRUE(target_insurance.Inject(50 * S));
  ASSERT_TRUE(target_insurance.ApplyPositionDelta(7, -2));

  const std::vector<std::uint8_t> before = ClearingSnapshot::Serialize(
      target_cash, target_positions, target_insurance);

  auto expect_untouched = [&](const std::vector<std::uint8_t>& corrupt,
                              SnapshotStatus expected) {
    EXPECT_EQ(ClearingSnapshot::Deserialize(corrupt, target_cash,
                                            target_positions,
                                            target_insurance),
              expected);
    EXPECT_EQ(ClearingSnapshot::Serialize(target_cash, target_positions,
                                          target_insurance),
              before);
    EXPECT_EQ(target_cash.GetWalletBalance(1), 500 * S);
    EXPECT_TRUE(target_cash.HasAccount(1));
    const Position* position = target_positions.FindPosition(1, 7);
    ASSERT_NE(position, nullptr);
    EXPECT_EQ(position->signed_qty, 4);
    EXPECT_EQ(position->entry_price, 100 * S);
    EXPECT_EQ(target_positions.AffectedAccounts(7).count(1), 1u);
    EXPECT_EQ(target_positions.AccountSymbols(1).count(7), 1u);
    EXPECT_EQ(target_insurance.wallet_balance(), 50 * S);
    EXPECT_EQ(target_insurance.GetPositionQty(7), -2);
  };

  std::vector<std::uint8_t> bad_checksum = MakeValidSmallBytes();
  bad_checksum.back() ^= 0x01;
  expect_untouched(bad_checksum, SnapshotStatus::kChecksumMismatch);

  std::vector<std::uint8_t> bad_payload = MakeValidSmallBytes();
  WriteLe64(bad_payload, 104, 10);
  FixChecksum(bad_payload);
  expect_untouched(bad_payload, SnapshotStatus::kCorruptPayload);

  std::vector<std::uint8_t> bad_magic = MakeValidSmallBytes();
  bad_magic[1] ^= 0x01;
  expect_untouched(bad_magic, SnapshotStatus::kInvalidMagic);
}

TEST(SnapshotTest, SaveToFileAndLoadFromFileRoundTrip) {
  const SmallScenario original = MakeSmallScenario();
  const std::vector<std::uint8_t> expected_bytes = ClearingSnapshot::Serialize(
      original.cash, original.positions, original.insurance);

  const std::string prefix =
      "/tmp/margin_clearing_snapshot_test_" +
      std::to_string(static_cast<long long>(::getpid()));
  const std::string path = prefix + ".bin";
  const std::string missing_path = prefix + "_missing.bin";
  ScopedFileCleanup path_guard{path};
  ScopedFileCleanup missing_guard{missing_path};
  std::remove(path.c_str());
  std::remove(missing_path.c_str());

  EXPECT_EQ(ClearingSnapshot::SaveToFile("", original.cash,
                                         original.positions,
                                         original.insurance),
            SnapshotStatus::kIoError);
  AccountCashLedger empty_path_cash;
  PositionLedger empty_path_positions;
  InsuranceFund empty_path_insurance;
  EXPECT_EQ(ClearingSnapshot::LoadFromFile("", empty_path_cash,
                                           empty_path_positions,
                                           empty_path_insurance),
            SnapshotStatus::kIoError);

  ASSERT_EQ(ClearingSnapshot::SaveToFile(path, original.cash,
                                         original.positions,
                                         original.insurance),
            SnapshotStatus::kOk);

  AccountCashLedger loaded_cash;
  PositionLedger loaded_positions;
  InsuranceFund loaded_insurance;
  ASSERT_EQ(ClearingSnapshot::LoadFromFile(path, loaded_cash, loaded_positions,
                                           loaded_insurance),
            SnapshotStatus::kOk);
  EXPECT_EQ(ClearingSnapshot::Serialize(loaded_cash, loaded_positions,
                                        loaded_insurance),
            expected_bytes);
  EXPECT_EQ(loaded_cash.GetWalletBalance(10), 995 * S);
  EXPECT_EQ(loaded_cash.GetWalletBalance(20), 2000 * S);
  EXPECT_EQ(loaded_positions.position_count(), 2u);
  const Position* loaded_position = loaded_positions.FindPosition(20, 1);
  ASSERT_NE(loaded_position, nullptr);
  EXPECT_EQ(loaded_position->signed_qty, -5);
  EXPECT_EQ(loaded_insurance.wallet_balance(), 10 * S);
  EXPECT_EQ(loaded_insurance.GetPositionQty(1), 4);

  AccountCashLedger untouched_cash;
  ASSERT_EQ(untouched_cash.Deposit(3, 100 * S), LedgerStatus::kOk);
  ASSERT_EQ(ClearingSnapshot::LoadFromFile(missing_path, untouched_cash,
                                           loaded_positions,
                                           loaded_insurance),
            SnapshotStatus::kIoError);
  EXPECT_EQ(untouched_cash.GetWalletBalance(3), 100 * S);
}
