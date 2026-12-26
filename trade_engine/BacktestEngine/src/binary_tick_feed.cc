#include "backtest/data_feed.h"

#include <limits>
#include <ostream>
#include <utility>

namespace backtest {

bool WriteBinaryTickFile(const std::string& path,
                         const std::vector<BinaryTickRecord>& records,
                         std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    if (error != nullptr) {
      *error = "failed to open binary tick file for writing: " + path;
    }
    return false;
  }

  constexpr std::size_t kRecordSize = sizeof(BinaryTickRecord);
  if (records.size() >
      std::numeric_limits<std::size_t>::max() / kRecordSize) {
    if (error != nullptr) {
      *error = "binary tick record payload size overflow: " + path;
    }
    return false;
  }
  const std::size_t payload_bytes = records.size() * kRecordSize;
  if (std::cmp_greater(payload_bytes,
                       std::numeric_limits<std::streamsize>::max())) {
    if (error != nullptr) {
      *error = "binary tick record payload too large to write: " + path;
    }
    return false;
  }

  BinaryTickHeader header;
  out.write(reinterpret_cast<const char*>(&header),
            static_cast<std::streamsize>(sizeof(header)));
  if (!records.empty()) {
    out.write(reinterpret_cast<const char*>(records.data()),
              static_cast<std::streamsize>(payload_bytes));
  }
  out.flush();
  if (!out.good()) {
    if (error != nullptr) {
      *error = "failed to write binary tick file: " + path;
    }
    return false;
  }
  return true;
}

BinaryTickFeed::BinaryTickFeed(std::string path) : path_(std::move(path)) {
  Open();
}

void BinaryTickFeed::Open() {
  stream_.close();
  stream_.clear();
  skipped_ = 0;
  last_error_.clear();
  stream_.open(path_, std::ios::binary | std::ios::in);
  if (!stream_.is_open()) {
    last_error_ = "failed to open binary tick file: " + path_;
    return;
  }

  BinaryTickHeader header;
  stream_.read(reinterpret_cast<char*>(&header),
               static_cast<std::streamsize>(sizeof(header)));
  if (stream_.gcount() != static_cast<std::streamsize>(sizeof(header))) {
    last_error_ = "failed to read binary tick header: " + path_;
    stream_.close();
    return;
  }
  if (header.magic != kBinaryTickMagic) {
    last_error_ = "invalid binary tick magic: " + path_;
    stream_.close();
    return;
  }
  if (header.version != kBinaryTickVersion) {
    last_error_ =
        "unsupported binary tick version: " + std::to_string(header.version);
    stream_.close();
    return;
  }
  if (header.record_size != sizeof(BinaryTickRecord)) {
    last_error_ = "invalid binary tick record size: " +
                  std::to_string(header.record_size);
    stream_.close();
    return;
  }
}

void BinaryTickFeed::Reset() { Open(); }

bool BinaryTickFeed::Next(Event* out) {
  if (out == nullptr) {
    return false;
  }
  if (!last_error_.empty() || !stream_.is_open()) {
    return false;
  }

  BinaryTickRecord record;
  while (true) {
    stream_.read(reinterpret_cast<char*>(&record),
                 static_cast<std::streamsize>(sizeof(record)));
    const std::streamsize got = stream_.gcount();
    if (got == 0) {
      if (!stream_.eof()) {
        last_error_ = "failed to read binary tick file: " + path_;
      }
      return false;
    }
    if (got != static_cast<std::streamsize>(sizeof(record))) {
      last_error_ = "truncated binary tick record: " + path_;
      return false;
    }
    if (record.price <= 0 || record.qty <= 0) {
      ++skipped_;
      continue;
    }

    TradeTickEvent tick;
    tick.symbol = record.symbol;
    tick.ts_ns = record.ts_ns;
    tick.price = record.price;
    tick.qty = record.qty;
    switch (record.side_code) {
      case kBinarySideUnknown:
        tick.aggressor_side = std::nullopt;
        break;
      case kBinarySideBuy:
        tick.aggressor_side = trading::Side::kBuy;
        break;
      case kBinarySideSell:
        tick.aggressor_side = trading::Side::kSell;
        break;
      default:
        ++skipped_;
        continue;
    }

    Event event;
    event.ts_ns = tick.ts_ns;
    event.priority = EventPriority::kMarketTick;
    event.seq = 0;
    event.payload = tick;
    *out = event;
    return true;
  }
}

std::size_t BinaryTickFeed::SkippedLines() const noexcept { return skipped_; }

const std::string& BinaryTickFeed::LastError() const noexcept {
  return last_error_;
}

}  // namespace backtest
