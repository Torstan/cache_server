#include "common/checked_int.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "cache/binlog.h"
#include "cache/zset_value.h"
#include "protocol/resp_codec.h"
#include "test_harness.h"

namespace {

template <typename To, typename From>
concept CanCheckedCast = requires(From v) { common::CheckedCast<To>(v); };

template <typename T>
concept CanCheckedAdd = requires(T a, T b) { common::CheckedAdd(a, b); };

template <typename T>
concept CanCheckedMul = requires(T a, T b) { common::CheckedMul(a, b); };

static_assert(CanCheckedCast<std::uint32_t, std::size_t>);
static_assert(!CanCheckedCast<bool, int>);
static_assert(!CanCheckedCast<int, bool>);
static_assert(!CanCheckedCast<int, double>);
static_assert(CanCheckedAdd<std::size_t>);
static_assert(!CanCheckedAdd<bool>);
static_assert(!CanCheckedAdd<std::int64_t>);
static_assert(CanCheckedMul<std::uint32_t>);
static_assert(!CanCheckedMul<bool>);
static_assert(!CanCheckedMul<int>);

template <typename Fn>
bool ThrowsOverflow(Fn&& fn) {
  try {
    (void)fn();
    return false;
  } catch (const std::overflow_error&) {
    return true;
  }
}

}  // namespace

CACHE_TEST(CheckedCastEnforcesAllSignednessAndWidthBoundaries) {
  // Unsigned -> narrower / wider unsigned
  test::Require(common::CheckedCast<std::uint16_t>(std::size_t{0}) == 0, "0 fits uint16_t");
  test::Require(common::CheckedCast<std::uint16_t>(std::size_t{65535}) == 65535,
                "UINT16_MAX fits uint16_t");
  test::Require(
      ThrowsOverflow([]() { return common::CheckedCast<std::uint16_t>(std::size_t{65536}); }),
      "65536 overflows uint16_t");
  test::Require(
      common::CheckedCast<std::uint32_t>(std::size_t{std::numeric_limits<std::uint32_t>::max()}) ==
          std::numeric_limits<std::uint32_t>::max(),
      "UINT32_MAX fits uint32_t");
  test::Require(ThrowsOverflow([]() {
                  return common::CheckedCast<std::uint32_t>(
                      std::size_t{std::numeric_limits<std::uint32_t>::max()} + 1);
                }),
                "UINT32_MAX + 1 overflows uint32_t");
  test::Require(common::CheckedCast<std::uint64_t>(std::uint8_t{255}) == 255,
                "widening unsigned preserves value");

  // Signed -> narrower / wider signed
  test::Require(common::CheckedCast<std::int16_t>(std::int64_t{-32768}) == -32768,
                "INT16_MIN fits int16_t");
  test::Require(common::CheckedCast<std::int16_t>(std::int64_t{32767}) == 32767,
                "INT16_MAX fits int16_t");
  test::Require(
      ThrowsOverflow([]() { return common::CheckedCast<std::int16_t>(std::int64_t{-32769}); }),
      "INT16_MIN - 1 overflows int16_t");
  test::Require(
      ThrowsOverflow([]() { return common::CheckedCast<std::int16_t>(std::int64_t{32768}); }),
      "INT16_MAX + 1 overflows int16_t");
  test::Require(common::CheckedCast<std::int64_t>(std::int16_t{-42}) == -42,
                "widening signed preserves negative value");

  // Signed -> unsigned
  test::Require(common::CheckedCast<std::uint32_t>(std::int64_t{0}) == 0, "0 fits uint32_t");
  test::Require(common::CheckedCast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ==
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()),
                "INT64_MAX fits uint64_t");
  test::Require(
      ThrowsOverflow([]() { return common::CheckedCast<std::uint32_t>(std::int64_t{-1}); }),
      "negative value rejected for unsigned target");
  test::Require(
      ThrowsOverflow([]() {
        return common::CheckedCast<std::uint64_t>(std::numeric_limits<std::int64_t>::min());
      }),
      "INT64_MIN rejected for uint64_t");
  test::Require(
      ThrowsOverflow([]() {
        return common::CheckedCast<std::uint32_t>(std::numeric_limits<std::int64_t>::max());
      }),
      "INT64_MAX overflows uint32_t");

  // Unsigned -> signed
  test::Require(common::CheckedCast<std::int32_t>(std::uint32_t{2147483647U}) == 2147483647,
                "INT32_MAX fits int32_t");
  test::Require(common::CheckedCast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()) ==
                    static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()),
                "UINT32_MAX fits int64_t");
  test::Require(ThrowsOverflow(
                    []() { return common::CheckedCast<std::int32_t>(std::uint32_t{2147483648U}); }),
                "INT32_MAX + 1 overflows int32_t");
  test::Require(
      ThrowsOverflow([]() {
        return common::CheckedCast<std::int64_t>(std::numeric_limits<std::uint64_t>::max());
      }),
      "UINT64_MAX overflows int64_t");
}

CACHE_TEST(CheckedAddDetectsUnsignedOverflowAcrossWidths) {
  test::Require(common::CheckedAdd<std::uint8_t>(200, 55) == 255, "uint8_t exact max succeeds");
  test::Require(ThrowsOverflow([]() { return common::CheckedAdd<std::uint8_t>(200, 56); }),
                "uint8_t overflow throws");
  const auto u32_max = std::numeric_limits<std::uint32_t>::max();
  test::Require(common::CheckedAdd<std::uint32_t>(u32_max, 0) == u32_max,
                "uint32_t max + 0 succeeds");
  test::Require(ThrowsOverflow([&]() { return common::CheckedAdd<std::uint32_t>(u32_max, 1); }),
                "uint32_t max + 1 throws");
  const auto sz_max = std::numeric_limits<std::size_t>::max();
  test::Require(common::CheckedAdd<std::size_t>(sz_max - 5, 5) == sz_max,
                "size_t exact max succeeds");
  test::Require(ThrowsOverflow([&]() { return common::CheckedAdd<std::size_t>(sz_max - 5, 6); }),
                "size_t overflow throws");
}

CACHE_TEST(CheckedMulAndSignedCheckedOpsDetectExtremes) {
  const auto sz_max = std::numeric_limits<std::size_t>::max();
  test::Require(common::CheckedMul<std::size_t>(0, sz_max) == 0, "0 * max == 0");
  test::Require(common::CheckedMul<std::size_t>(sz_max, 0) == 0, "max * 0 == 0");
  test::Require(common::CheckedMul<std::size_t>(sz_max / 5, 5) <= sz_max, "exact floor mul ok");
  test::Require(
      ThrowsOverflow([&]() { return common::CheckedMul<std::size_t>(sz_max / 5 + 1, 5); }),
      "mul overflow throws");

  const auto i64_min = std::numeric_limits<std::int64_t>::min();
  const auto i64_max = std::numeric_limits<std::int64_t>::max();
  std::int64_t out = 0;
  test::Require(common::TryCheckedAddInt64(i64_max - 1, 1, &out) && out == i64_max,
                "signed add at max boundary");
  test::Require(!common::TryCheckedAddInt64(i64_max, 1, &out), "signed add positive overflow");
  test::Require(!common::TryCheckedAddInt64(i64_min, -1, &out), "signed add negative overflow");
  test::Require(common::TryCheckedAddInt64(i64_max, i64_min, &out) && out == -1,
                "signed add opposite extremes");

  test::Require(common::TryCheckedSubInt64(i64_min + 1, 1, &out) && out == i64_min,
                "signed sub at min boundary");
  test::Require(!common::TryCheckedSubInt64(i64_min, 1, &out), "signed sub underflow");
  test::Require(!common::TryCheckedSubInt64(i64_max, -1, &out), "signed sub overflow");
  test::Require(!common::TryCheckedSubInt64(0, i64_min, &out), "0 - INT64_MIN overflows");
  test::Require(common::TryCheckedSubInt64(-1, i64_min, &out) && out == i64_max,
                "-1 - INT64_MIN == INT64_MAX");
}

CACHE_TEST(AppendIntegerFastFormatsInt64ExtremesWithoutUnsignedUnderflow) {
  std::string out;
  protocol::AppendIntegerFast(std::numeric_limits<std::int64_t>::min(), &out);
  protocol::AppendIntegerFast(-1, &out);
  protocol::AppendIntegerFast(0, &out);
  protocol::AppendIntegerFast(1, &out);
  protocol::AppendIntegerFast(std::numeric_limits<std::int64_t>::max(), &out);
  test::RequireEqual(out,
                     ":-9223372036854775808\r\n"
                     ":-1\r\n"
                     ":0\r\n"
                     ":1\r\n"
                     ":9223372036854775807\r\n",
                     "int64 extremes serialize cleanly");
}

CACHE_TEST(ScoreBTreeInsertSplitEraseMergePreservesOrderAndCounts) {
  cache::ScoreBTree tree;
  std::vector<std::string> members;
  members.reserve(100);
  for (int i = 0; i < 100; ++i) {
    members.push_back("m:" + std::to_string(i));
    tree = tree.Insert(static_cast<double>(i), members.back());
  }
  test::Require(tree.Size() == 100, "inserted 100 members across multiple leaves");
  // Erase enough entries from middle leaves to trigger CanMergeLeaves / MergeLeaves.
  for (int i = 10; i < 70; ++i) {
    tree = tree.Erase(static_cast<double>(i), members[static_cast<std::size_t>(i)]);
  }
  test::Require(tree.Size() == 40, "size after bulk erase and leaf merges is exact");
  test::Require(tree.Rank(0.0, "m:0", false) == 0, "first member rank stays 0");
  test::Require(tree.Rank(99.0, "m:99", false) == 39, "last member rank stays 39");
  std::size_t visited = 0;
  double prev_score = -1.0;
  tree.VisitByRank(0, tree.Size(), false, [&](std::string_view, double score) {
    test::Require(score > prev_score, "merged leaves remain strictly ordered");
    prev_score = score;
    ++visited;
  });
  test::Require(visited == 40, "VisitByRank visits every remaining entry");
}

CACHE_TEST(BinlogBufferAppendViewsRoundTripsAfterCheckedGuards) {
  cache::BinlogBuffer buf;
  const std::array<std::string_view, 3> args = {"SET", "k", "value"};
  buf.AppendViews(cache::BinlogRecordMeta{1, 1000, 2000}, args);
  const auto records = buf.CopyAfter(0, 10);
  test::Require(records.size() == 1 && records[0].args.size() == 3 && records[0].args[2] == "value",
                "binlog AppendViews round-trips cleanly");
}
