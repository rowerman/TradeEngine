#include "te/net/base/copyable.h"
#include "te/net/base/noncopyable.h"
#include "te/net/base/timestamp.h"

#include <cstdint>
#include <ctime>
#include <iostream>
#include <string>
#include <type_traits>

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    ++failures;
  }
}

bool ExpectStringEqual(const std::string& actual, const std::string& expected,
                       const char* label) {
  if (actual == expected) {
    return true;
  }
  std::cerr << label << ": expected \"" << expected << "\", got \"" << actual
            << "\"\n";
  return false;
}

class NonCopyableProbe : public te::net::NonCopyable {
 public:
  NonCopyableProbe() = default;
  NonCopyableProbe(const NonCopyableProbe&) = default;
  NonCopyableProbe& operator=(const NonCopyableProbe&) = default;
  ~NonCopyableProbe() = default;
};

struct Bare : te::net::NonCopyable {};

class CopyableProbe : public te::net::Copyable {
 public:
  explicit CopyableProbe(int value = 0) : value(value) {}
  CopyableProbe(const CopyableProbe&) = default;
  CopyableProbe& operator=(const CopyableProbe&) = default;
  ~CopyableProbe() = default;

  int value;
};

static_assert(!std::is_copy_constructible_v<NonCopyableProbe>);
static_assert(!std::is_copy_assignable_v<NonCopyableProbe>);
static_assert(!std::is_copy_constructible_v<Bare>);
static_assert(!std::is_copy_assignable_v<Bare>);
static_assert(!std::is_move_constructible_v<Bare>);
static_assert(!std::is_move_assignable_v<Bare>);
static_assert(std::is_copy_constructible_v<CopyableProbe>);
static_assert(std::is_copy_assignable_v<CopyableProbe>);
static_assert(std::is_copy_constructible_v<te::net::Timestamp>);
static_assert(std::is_copy_assignable_v<te::net::Timestamp>);
static_assert(std::is_trivially_copyable_v<te::net::Timestamp>);
static_assert(sizeof(te::net::Timestamp) == sizeof(int64_t));
static_assert(te::net::Timestamp::kMicroSecondsPerSecond == 1'000'000);

}  // namespace

#define CHECK(expression) Check((expression), #expression, __LINE__)

int main() {
  using te::net::AddTime;
  using te::net::TimeDifference;
  using te::net::Timestamp;

  CopyableProbe source(7);
  CopyableProbe copied(source);
  CopyableProbe assigned(0);
  assigned = source;
  CHECK(copied.value == 7);
  CHECK(assigned.value == 7);

  Timestamp default_timestamp;
  CHECK(default_timestamp.MicroSecondsSinceEpoch() == 0);
  CHECK(default_timestamp.SecondsSinceEpoch() == 0);
  CHECK(!default_timestamp.Valid());

  Timestamp invalid_timestamp = Timestamp::Invalid();
  CHECK(invalid_timestamp == default_timestamp);
  CHECK(invalid_timestamp.MicroSecondsSinceEpoch() == 0);
  CHECK(!invalid_timestamp.Valid());

  Timestamp explicit_timestamp(1'700'000'001'234'567);
  CHECK(explicit_timestamp.MicroSecondsSinceEpoch() == 1'700'000'001'234'567);
  CHECK(explicit_timestamp.SecondsSinceEpoch() == 1'700'000'001);
  CHECK(explicit_timestamp.Valid());

  Timestamp first(123);
  Timestamp second(456);
  first.Swap(second);
  CHECK(first.MicroSecondsSinceEpoch() == 456);
  CHECK(second.MicroSecondsSinceEpoch() == 123);

  Timestamp self_swap(789);
  self_swap.Swap(self_swap);
  CHECK(self_swap.MicroSecondsSinceEpoch() == 789);

  Timestamp low(100);
  Timestamp same_low(100);
  Timestamp high(101);
  CHECK(low < high);
  CHECK(!(high < low));
  CHECK(low <= high);
  CHECK(low <= same_low);
  CHECK(!(high <= low));
  CHECK(high > low);
  CHECK(high >= low);
  CHECK(low >= same_low);
  CHECK(!(low > same_low));
  CHECK(!(low < same_low));
  CHECK(low == same_low);
  CHECK(!(low == high));
  CHECK(low != high);
  CHECK(!(low != same_low));

  const Timestamp base(1'000'000);
  CHECK(AddTime(Timestamp(0), 2.01) == Timestamp(2'010'000));
  CHECK(AddTime(base, 2.25) == Timestamp(3'250'000));
  CHECK(AddTime(base, 0.0) == base);
  CHECK(AddTime(base, -0.5) == Timestamp(500'000));
  CHECK(AddTime(Timestamp(0), -2.01) == Timestamp(-2'010'000));
  CHECK(base == Timestamp(1'000'000));
  CHECK(TimeDifference(Timestamp(3'250'000), base) == 2.25);
  CHECK(TimeDifference(base, Timestamp(3'250'000)) == -2.25);
  CHECK(TimeDifference(base, base) == 0.0);
  CHECK(TimeDifference(Timestamp(1), Timestamp(0)) == 1.0 / 1'000'000.0);

  const Timestamp from_seconds = Timestamp::FromUnixTime(946'782'245);
  CHECK(from_seconds.MicroSecondsSinceEpoch() == 946'782'245'000'000);
  CHECK(from_seconds.SecondsSinceEpoch() == 946'782'245);
  CHECK(Timestamp::FromUnixTime(0) == Timestamp::Invalid());
  CHECK(!Timestamp::FromUnixTime(0).Valid());
  CHECK(Timestamp::FromUnixTime(-1) == Timestamp(-1'000'000));
  CHECK(Timestamp::FromUnixTime(-1, 500'000) == Timestamp(-500'000));

  const Timestamp known_time = Timestamp::FromUnixTime(946'782'245, 123'456);
  CHECK(known_time.MicroSecondsSinceEpoch() == 946'782'245'123'456);
  CHECK(known_time.Valid());
  CHECK(ExpectStringEqual(known_time.ToString(), "946782245.123456",
                          "Timestamp::ToString"));
  CHECK(ExpectStringEqual(known_time.ToFormattedString(true),
                          "20000102 03:04:05.123456",
                          "Timestamp::ToFormattedString(true)"));
  CHECK(ExpectStringEqual(known_time.ToFormattedString(false),
                          "20000102 03:04:05",
                          "Timestamp::ToFormattedString(false)"));
  CHECK(ExpectStringEqual(known_time.ToFormattedString(),
                          "20000102 03:04:05.123456",
                          "Timestamp::ToFormattedString(default)"));

  CHECK(ExpectStringEqual(default_timestamp.ToString(), "0.000000",
                          "epoch Timestamp::ToString"));
  CHECK(ExpectStringEqual(default_timestamp.ToFormattedString(true),
                          "19700101 00:00:00.000000",
                          "epoch Timestamp::ToFormattedString(true)"));
  CHECK(ExpectStringEqual(default_timestamp.ToFormattedString(false),
                          "19700101 00:00:00",
                          "epoch Timestamp::ToFormattedString(false)"));

  const Timestamp negative_one(-1);
  CHECK(ExpectStringEqual(negative_one.ToString(), "-0.000001",
                          "negative one Timestamp::ToString"));
  CHECK(ExpectStringEqual(negative_one.ToFormattedString(true),
                          "19691231 23:59:59.999999",
                          "negative one Timestamp::ToFormattedString(true)"));
  CHECK(ExpectStringEqual(negative_one.ToFormattedString(false),
                          "19691231 23:59:59",
                          "negative one Timestamp::ToFormattedString(false)"));

  const Timestamp negative_one_and_half(-1'500'000);
  CHECK(ExpectStringEqual(negative_one_and_half.ToString(), "-1.500000",
                          "negative fractional Timestamp::ToString"));
  CHECK(ExpectStringEqual(negative_one_and_half.ToFormattedString(true),
                          "19691231 23:59:58.500000",
                          "negative fractional Timestamp::ToFormattedString(true)"));
  CHECK(ExpectStringEqual(negative_one_and_half.ToFormattedString(false),
                          "19691231 23:59:58",
                          "negative fractional Timestamp::ToFormattedString(false)"));

  CHECK(!Timestamp(INT64_MIN).ToFormattedString(true).empty());
  CHECK(!Timestamp(INT64_MAX).ToFormattedString(true).empty());

  Timestamp original(42);
  Timestamp timestamp_copy(original);
  Timestamp timestamp_assigned;
  timestamp_assigned = original;
  CHECK(timestamp_copy == original);
  CHECK(timestamp_assigned == original);

  const Timestamp current = Timestamp::Now();
  CHECK(current.Valid());
  CHECK(current.MicroSecondsSinceEpoch() != 0);
  const Timestamp system_time =
      Timestamp::FromUnixTime(std::time(nullptr));
  const double clock_drift = TimeDifference(current, system_time);
  CHECK(clock_drift >= -2.0);
  CHECK(clock_drift <= 2.0);

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
