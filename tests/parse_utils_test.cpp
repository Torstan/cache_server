#include "common/parse_utils.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "test_harness.h"

CACHE_TEST(ParseInt64Valid) {
  std::int64_t v = 0;
  test::Require(common::ParseInt64("123", &v), "positive");
  test::Require(v == 123, "value 123");
  test::Require(common::ParseInt64("-456", &v), "negative");
  test::Require(v == -456, "value -456");
  test::Require(common::ParseInt64("0", &v), "zero");
  test::Require(v == 0, "value 0");
}

CACHE_TEST(ParseInt64Invalid) {
  std::int64_t v = 0;
  test::Require(!common::ParseInt64("", &v), "empty");
  test::Require(!common::ParseInt64("abc", &v), "alpha");
  test::Require(!common::ParseInt64("12.34", &v), "decimal");
  test::Require(!common::ParseInt64("123abc", &v), "trailing");
  test::Require(!common::ParseInt64(" 123", &v), "leading whitespace");
  test::Require(!common::ParseInt64("123 ", &v), "trailing whitespace");
  test::Require(!common::ParseInt64("-0", &v), "negative zero");
  test::Require(!common::ParseInt64("00", &v), "double zero");
  test::Require(!common::ParseInt64("007", &v), "leading zero");
  test::Require(!common::ParseInt64("-01", &v), "negative leading zero");
  test::Require(!common::ParseInt64(std::string_view("123\0abc", 7), &v), "embedded nul");
}

CACHE_TEST(ParseRedisDoubleValid) {
  double v = 0.0;
  test::Require(common::ParseRedisDouble("3.14", &v), "decimal");
  test::Require(std::abs(v - 3.14) < 0.001, "value 3.14");
  test::Require(common::ParseRedisDouble("-2.5", &v), "negative");
  test::Require(std::abs(v + 2.5) < 0.001, "value -2.5");
  test::Require(common::ParseRedisDouble("1e-320", &v), "subnormal");
  test::Require(v > 0.0 && v < 1e-319, "subnormal value");
  test::Require(common::ParseRedisDouble("inf", &v) && std::isinf(v) && v > 0, "inf");
  test::Require(common::ParseRedisDouble("+inf", &v) && std::isinf(v) && v > 0, "+inf");
  test::Require(common::ParseRedisDouble("-inf", &v) && std::isinf(v) && v < 0, "-inf");
  test::Require(common::ParseRedisDouble("+3.14", &v) && std::abs(v - 3.14) < 0.001, "+3.14");
  test::Require(common::ParseRedisDouble(".5", &v) && v == 0.5, ".5");
  test::Require(common::ParseRedisDouble("0x1.8p1", &v) && v == 3.0, "hex float");
  test::Require(common::ParseRedisDouble("-0x1.8p1", &v) && v == -3.0, "negative hex float");
}

CACHE_TEST(ParseRedisDoubleInvalid) {
  double v = 0.0;
  test::Require(!common::ParseRedisDouble("", &v), "empty");
  test::Require(!common::ParseRedisDouble("abc", &v), "alpha");
  test::Require(!common::ParseRedisDouble("nan", &v), "nan");
  test::Require(!common::ParseRedisDouble("1e309", &v), "overflow");
  test::Require(!common::ParseRedisDouble("1e-400", &v), "underflow to zero");
  test::Require(!common::ParseRedisDouble(" 1.5", &v), "leading whitespace");
  test::Require(!common::ParseRedisDouble("++1", &v), "double sign");
  test::Require(!common::ParseRedisDouble("0xinf", &v), "hex inf");
  test::Require(!common::ParseRedisDouble("0x", &v), "bare hex prefix");
  test::Require(!common::ParseRedisDouble(std::string_view("3.14\0x", 6), &v), "embedded nul");
}

CACHE_TEST(FormatToBufferHandlesEdgeValues) {
  std::array<char, 64> buf{};
  test::RequireEqual(common::FormatInt64ToBuffer(0, buf), "0", "int 0");
  test::RequireEqual(common::FormatInt64ToBuffer(-1, buf), "-1", "int -1");
  test::RequireEqual(common::FormatInt64ToBuffer(std::numeric_limits<std::int64_t>::min(), buf),
                     "-9223372036854775808", "int min");
  test::RequireEqual(common::FormatInt64ToBuffer(std::numeric_limits<std::int64_t>::max(), buf),
                     "9223372036854775807", "int max");
  test::RequireEqual(common::FormatUint64ToBuffer(std::numeric_limits<std::uint64_t>::max(), buf),
                     "18446744073709551615", "uint max");
  test::RequireEqual(common::FormatDoubleToBuffer(-0.0, buf), "0", "double -0");
  test::RequireEqual(common::FormatDoubleToBuffer(std::numeric_limits<double>::infinity(), buf),
                     "inf", "double +inf");
  test::RequireEqual(common::FormatDoubleToBuffer(-std::numeric_limits<double>::infinity(), buf),
                     "-inf", "double -inf");

  // Exact integers, fractions, scientific notation, and subnormals must match "%.17g".
  const double samples[] = {
      0.0,
      1.0,
      -42.0,
      9007199254740991.0,
      9007199254740992.0,
      -9007199254740992.0,
      9007199254740994.0,
      1e16,
      1e17,
      0.1,
      0.1 + 0.2,
      1.5,
      -2.5,
      100.5,
      2.25,
      1e-4,
      1e-5,
      1.5e20,
      1.5e-10,
      1e-308,
      1e-320,
      1e308,
      std::numeric_limits<double>::min(),
      std::numeric_limits<double>::denorm_min(),
      std::numeric_limits<double>::max(),
      std::numeric_limits<double>::lowest(),
  };
  for (double v : samples) {
    char expected[64];
    const int n = std::snprintf(expected, sizeof(expected), "%.17g", v);
    test::Require(n > 0 && static_cast<std::size_t>(n) < sizeof(expected), "snprintf reference");
    const std::string_view actual = common::FormatDoubleToBuffer(v, buf);
    test::RequireEqual(actual, std::string_view(expected, static_cast<std::size_t>(n)),
                       "FormatDoubleToBuffer matches %.17g");
    double parsed = 0.0;
    test::Require(common::ParseRedisDouble(actual, &parsed) && parsed == v,
                  "FormatDoubleToBuffer round-trips losslessly");
  }

  // Empty and tight buffers fail safely with empty view.
  test::Require(common::FormatInt64ToBuffer(42, std::span<char>{}).empty(),
                "FormatInt64ToBuffer rejects empty span");
  test::Require(common::FormatUint64ToBuffer(42, std::span<char>{}).empty(),
                "FormatUint64ToBuffer rejects empty span");
  test::Require(common::FormatDoubleToBuffer(1.25, std::span<char>{}).empty(),
                "FormatDoubleToBuffer rejects empty span");
  std::array<char, 2> tiny{};
  test::Require(common::FormatDoubleToBuffer(12345.0, tiny).empty(),
                "integer fast path rejects too-small buffer");
  test::Require(common::FormatDoubleToBuffer(1.23456, tiny).empty(),
                "float path rejects too-small buffer");
}

CACHE_TEST(FormatDoubleToBufferConcurrentThreadsAreConsistent) {
  std::atomic<bool> failed{false};
  std::vector<std::thread> threads;
  threads.reserve(4);
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t]() {
      std::array<char, 64> buf{};
      for (int i = 0; i < 5000; ++i) {
        const double iv = static_cast<double>(i * 17 - 40000 + t);
        const std::string_view is = common::FormatDoubleToBuffer(iv, buf);
        double back = 0.0;
        if (!common::ParseRedisDouble(is, &back) || back != iv) {
          failed.store(true, std::memory_order_relaxed);
          return;
        }
        const double fv = static_cast<double>(i) * 0.125 + 0.03125 + static_cast<double>(t) * 1e-4;
        const std::string_view fs = common::FormatDoubleToBuffer(fv, buf);
        if (!common::ParseRedisDouble(fs, &back) || back != fv) {
          failed.store(true, std::memory_order_relaxed);
          return;
        }
      }
    });
  }
  for (auto& th : threads) th.join();
  test::Require(!failed.load(std::memory_order_relaxed),
                "concurrent FormatDoubleToBuffer calls stay lossless");
}

CACHE_TEST(ToUpperAscii) {
  test::RequireEqual(common::ToUpperAscii("hello"), "HELLO", "lower");
  test::RequireEqual(common::ToUpperAscii("WORLD"), "WORLD", "upper");
  test::RequireEqual(common::ToUpperAscii("set123"), "SET123", "mixed");
}
