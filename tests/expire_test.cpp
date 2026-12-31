#include <array>
#include <cstdint>
#include <string_view>

#include "cache/cache_engine.h"
#include "cache/redis_object.h"
#include "common/hash.h"
#include "expire/expire_sweeper.h"
#include "resp_test_utils.h"
#include "test_harness.h"

CACHE_TEST(ExpireSweeperDeletesExpiredKeysViaWritePath) {
  cache::CacheEngine engine;
  const std::uint64_t now_us = 1'000'000;

  engine.MutateKey(
      "b7p",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("v")};
      },
      [](auto&& emit) {
        const std::array<std::string_view, 3> views = {"SET", "b7p", "v"};
        emit(views);
      },
      now_us);

  test::Require(engine.Expire("b7p", 1, now_us), "expire succeeds");
  test::Require(common::SlotForKey("b7p") == 0, "test key is in first slot");

  expire::ExpireSweeper sweeper(&engine, 8);
  std::size_t deleted = sweeper.SweepOnce(now_us + 2'000'000);
  test::Require(deleted == 1, "one expired key deleted");
  test::Require(!test::GetObject(engine, "b7p", now_us + 2'000'000).has_value(),
                "expired key is gone");
}
