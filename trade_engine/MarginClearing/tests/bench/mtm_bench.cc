#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>

#include "margin/cash_ledger.h"
#include "margin/liquidation_engine.h"
#include "margin/position_ledger.h"
#include "margin/risk_tier.h"
#include "margin/types.h"

namespace {

using margin::AccountCashLedger;
using margin::AccountId;
using margin::Amount;
using margin::kClearingScale;
using margin::LiquidationConfig;
using margin::LiquidationEngine;
using margin::LedgerStatus;
using margin::MarginMode;
using margin::PositionLedger;
using margin::PositionStatus;
using margin::Price;
using margin::Qty;
using margin::RiskTier;
using margin::RiskTierStatus;
using margin::RiskTierTable;
using margin::ScanResult;
using margin::SymbolId;

constexpr AccountId kAccountCount = 100'000;
constexpr SymbolId kSymbolCount = 10;
constexpr AccountId kHotAccountLast = 5'000;  // accounts 1..5000 on symbol 10
constexpr SymbolId kHotSymbol = 10;
constexpr SymbolId kColdSymbolFirst = 1;
constexpr SymbolId kColdSymbolLast = 9;
constexpr int kRounds = 20;
constexpr Amount kScale = kClearingScale;
constexpr std::uint64_t kSeed = 42;

[[nodiscard]] RiskTierTable MakeTierTable() {
  RiskTierTable table;
  RiskTier tier;
  tier.max_notional = 1'000'000'000 * kScale;
  tier.maint_margin_bps = 500;
  tier.close_fee_bps = 5;
  tier.max_leverage = 10;
  tier.maint_amount = 0;
  const auto validation = table.Load({tier});
  if (validation.status != RiskTierStatus::kOk) {
    std::cerr << "failed to load risk tier table\n";
    std::exit(1);
  }
  return table;
}

void PrintProcMemory(const char* label) {
  std::ifstream status("/proc/self/status");
  if (!status) {
    std::cout << "  " << label << ": unavailable\n";
    return;
  }
  bool found_rss = false;
  bool found_hwm = false;
  std::size_t rss_kb = 0;
  std::size_t hwm_kb = 0;
  std::string line;
  while (std::getline(status, line)) {
    if (line.rfind("VmRSS:", 0) == 0) {
      std::istringstream iss(line.substr(6));
      if (iss >> rss_kb) {
        found_rss = true;
      }
    } else if (line.rfind("VmHWM:", 0) == 0) {
      std::istringstream iss(line.substr(6));
      if (iss >> hwm_kb) {
        found_hwm = true;
      }
    }
  }
  if (found_rss) {
    std::cout << "  " << label << " VmRSS: " << rss_kb << " kB (" << std::fixed
              << std::setprecision(2) << static_cast<double>(rss_kb) / 1024.0
              << " MiB)";
    if (found_hwm) {
      std::cout << " | VmHWM: " << hwm_kb << " kB (" << std::fixed
                << std::setprecision(2) << static_cast<double>(hwm_kb) / 1024.0
                << " MiB)";
    }
    std::cout << '\n';
  } else {
    std::cout << "  " << label << ": unavailable\n";
  }
}

}  // namespace

int main() {
  std::mt19937_64 rng(kSeed);
  std::uniform_int_distribution<Qty> qty_dist(1, 40);
  std::uniform_int_distribution<int> side_dist(0, 1);
  std::uniform_int_distribution<int> entry_offset_dist(-150, 150);
  std::uniform_int_distribution<std::int64_t> wallet_bps_dist(480, 2500);

  AccountCashLedger cash;
  PositionLedger positions;

  std::array<Price, kSymbolCount + 1> base_marks{};
  std::unordered_map<SymbolId, Amount> contract_multipliers;
  std::unordered_map<SymbolId, RiskTierTable> tier_tables;
  const RiskTierTable tier_table = MakeTierTable();
  for (SymbolId symbol = 1; symbol <= kSymbolCount; ++symbol) {
    base_marks[symbol] =
        static_cast<Price>(100 + 10 * static_cast<std::int64_t>(symbol - 1)) *
        kScale;
    contract_multipliers.emplace(symbol, kScale);
    tier_tables.emplace(symbol, tier_table);
  }

  const auto setup_start = std::chrono::steady_clock::now();
  for (AccountId id = 1; id <= kAccountCount; ++id) {
    SymbolId symbol = kHotSymbol;
    if (id > kHotAccountLast) {
      const AccountId offset = id - kHotAccountLast - 1;
      symbol = kColdSymbolFirst +
               static_cast<SymbolId>(
                   offset % (kColdSymbolLast - kColdSymbolFirst + 1));
    }

    const Price mark = base_marks[symbol];
    const Qty qty = qty_dist(rng);
    const Qty signed_qty = side_dist(rng) == 0 ? qty : -qty;
    const Price entry_price =
        mark + mark * static_cast<Price>(entry_offset_dist(rng)) /
                   margin::kBpsScale;
    const std::int64_t notional = qty * mark;
    const Amount wallet =
        notional * wallet_bps_dist(rng) / margin::kBpsScale;

    if (cash.Deposit(id, wallet) != LedgerStatus::kOk) {
      std::cerr << "deposit failed for account " << id << '\n';
      return 1;
    }
    if (positions.ApplyFill(id, symbol, signed_qty, entry_price, kScale,
                            MarginMode::kCross)
            .status != PositionStatus::kOk) {
      std::cerr << "apply fill failed for account " << id << '\n';
      return 1;
    }
  }
  const auto setup_end = std::chrono::steady_clock::now();
  const double setup_ms =
      std::chrono::duration<double, std::milli>(setup_end - setup_start)
          .count();

  std::cout << "=== MarginClearing 100,000-Account MTM Benchmark (F4.2) ===\n";
  std::cout << "Accounts: " << positions.position_count() << " | Symbols: "
            << positions.indexed_symbol_count() << " | Rounds: " << kRounds
            << " (after 1 warmup) | Setup: " << std::fixed
            << std::setprecision(1) << setup_ms << " ms\n";

  std::unordered_map<SymbolId, Price> mark_prices;
  for (SymbolId symbol = 1; symbol <= kSymbolCount; ++symbol) {
    mark_prices.emplace(symbol, base_marks[symbol]);
  }

  double full_avg_ms = 0.0;
  double partial_avg_ms = 0.0;

  // 1. Full MTM scan across all 10 symbols (all 100,000 accounts).
  {
    LiquidationEngine engine(LiquidationConfig{});
    std::size_t evaluated = 0;
    std::size_t warnings = 0;
    std::size_t liquidations = 0;

    auto run_full_round = [&](int round) {
      for (SymbolId symbol = 1; symbol <= kSymbolCount; ++symbol) {
        if (round >= 0) {
          const std::int64_t delta_bps =
              ((static_cast<std::int64_t>(round) +
                static_cast<std::int64_t>(symbol)) %
                   7 -
               3) *
              5;
          mark_prices[symbol] =
              base_marks[symbol] *
              (margin::kBpsScale + delta_bps) / margin::kBpsScale;
        }
        const ScanResult scan = engine.ScanSymbol(
            symbol, positions, cash, mark_prices, contract_multipliers,
            tier_tables);
        if (scan.status != margin::LiquidationStatus::kOk) {
          std::cerr << "full scan failed on symbol " << symbol << '\n';
          std::exit(1);
        }
        evaluated += scan.accounts_evaluated;
        warnings += scan.warning_accounts.size();
        liquidations += scan.liquidation_accounts.size();
      }
    };

    run_full_round(-1);  // warmup without mark perturbation
    evaluated = 0;
    warnings = 0;
    liquidations = 0;

    const auto start = std::chrono::steady_clock::now();
    for (int round = 0; round < kRounds; ++round) {
      run_full_round(round);
    }
    const auto end = std::chrono::steady_clock::now();

    const double total_ms =
        std::chrono::duration<double, std::milli>(end - start).count();
    const double avg_ms = total_ms / kRounds;
    const double accounts_per_sec =
        total_ms > 0.0
            ? static_cast<double>(kAccountCount) * kRounds / (total_ms / 1000.0)
            : 0.0;
    full_avg_ms = avg_ms;

    std::cout << "\n[All-symbol MTM refresh: " << kSymbolCount
              << " symbols, " << kAccountCount
              << " single-position accounts]\n";
    std::cout << "  ms/round: " << std::fixed << std::setprecision(3) << avg_ms
              << " ms\n";
    std::cout << "  accounts/sec: " << std::fixed << std::setprecision(0)
              << accounts_per_sec << "\n";
    std::cout << "  accounts_evaluated=" << evaluated
              << " warnings=" << warnings
              << " liquidations=" << liquidations << '\n';
  }

  // 2. Inverted-index partial MTM scan for hot symbol 10 (5,000 accounts).
  {
    LiquidationEngine engine(LiquidationConfig{});
    std::size_t evaluated = 0;
    std::size_t warnings = 0;
    std::size_t liquidations = 0;

    auto run_partial_round = [&](int round) {
      if (round >= 0) {
        const std::int64_t delta_bps =
            ((static_cast<std::int64_t>(round) % 7) - 3) * 5;
        mark_prices[kHotSymbol] =
            base_marks[kHotSymbol] * (margin::kBpsScale + delta_bps) /
            margin::kBpsScale;
      }
      const ScanResult scan = engine.ScanSymbol(
          kHotSymbol, positions, cash, mark_prices, contract_multipliers,
          tier_tables);
      if (scan.status != margin::LiquidationStatus::kOk) {
        std::cerr << "partial scan failed on symbol " << kHotSymbol << '\n';
        std::exit(1);
      }
      evaluated += scan.accounts_evaluated;
      warnings += scan.warning_accounts.size();
      liquidations += scan.liquidation_accounts.size();
    };

    mark_prices[kHotSymbol] = base_marks[kHotSymbol];
    run_partial_round(-1);  // warmup
    evaluated = 0;
    warnings = 0;
    liquidations = 0;

    const auto start = std::chrono::steady_clock::now();
    for (int round = 0; round < kRounds; ++round) {
      run_partial_round(round);
    }
    const auto end = std::chrono::steady_clock::now();

    const double total_ms =
        std::chrono::duration<double, std::milli>(end - start).count();
    const double avg_ms = total_ms / kRounds;
    const double hot_accounts = static_cast<double>(kHotAccountLast);
    const double accounts_per_sec =
        total_ms > 0.0 ? hot_accounts * kRounds / (total_ms / 1000.0) : 0.0;
    partial_avg_ms = avg_ms;

    std::cout << "\n[Single hot-symbol inverted-index refresh: symbol "
              << kHotSymbol << ", " << kHotAccountLast
              << " accounts (5% subset)]\n";
    std::cout << "  ms/round: " << std::fixed << std::setprecision(3) << avg_ms
              << " ms\n";
    std::cout << "  accounts/sec: " << std::fixed << std::setprecision(0)
              << accounts_per_sec << "\n";
    std::cout << "  accounts_evaluated=" << evaluated
              << " warnings=" << warnings
              << " liquidations=" << liquidations << '\n';
    std::cout << "  speedup (all_symbols_ms / hot_subset_ms): " << std::fixed
              << std::setprecision(2)
              << (partial_avg_ms > 0.0 ? full_avg_ms / partial_avg_ms : 0.0)
              << "x\n";
  }

  // 3. Memory estimate.
  std::cout << "\n[Memory]\n";
  PrintProcMemory("post-scan");

  return 0;
}
