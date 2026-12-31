#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/cache_engine.h"
#include "cache/redis_object.h"
#include "common/hash.h"
#include "resp_test_utils.h"
#include "test_harness.h"

namespace {

auto EmitViews(std::vector<std::string_view> views) {
  return [views = std::move(views)](auto&& emit) { emit(views); };
}

bool PutObject(cache::CacheEngine& engine, std::string_view key, cache::RedisObject obj,
               std::initializer_list<std::string_view> args, std::uint64_t now_us) {
  return engine.MutateKey(
      key, [&](const cache::RedisObject*) { return cache::MutationResult{true, std::move(obj)}; },
      EmitViews(std::vector<std::string_view>(args)), now_us);
}

}  // namespace

CACHE_TEST(GenericSetAndGet) {
  cache::CacheEngine engine;
  const std::uint64_t now = 1'000'000;

  const bool changed =
      PutObject(engine, "k", cache::RedisObject::MakeString("v"), {"SET", "k", "v"}, now);
  test::Require(changed, "set changed");
  test::Require(engine.SlotPublishedSeq(common::SlotForKey("k")) == 1, "first write seq is 1");

  auto obj = test::GetObject(engine, "k", now);
  test::Require(obj.has_value(), "get found");
  const cache::PackedString* value = obj.value().StringValue();
  test::Require(value != nullptr, "string pointer exists");
  test::RequireEqual(value->ToString(), "v", "value");
}

CACHE_TEST(GenericGetMissing) {
  cache::CacheEngine engine;
  auto obj = test::GetObject(engine, "missing", 1'000'000);
  test::Require(!obj.has_value(), "get missing returns nullopt");
}

CACHE_TEST(GenericUpdateCreates) {
  cache::CacheEngine engine;
  const std::uint64_t now = 1'000'000;

  const bool changed = engine.MutateKey(
      "k",
      [](const cache::RedisObject* existing) -> cache::MutationResult {
        test::Require(existing == nullptr, "no existing");
        return {true, cache::RedisObject::MakeString("new")};
      },
      EmitViews({"SET", "k", "new"}), now);

  test::Require(changed, "created key changed slot");
  auto obj = test::GetObject(engine, "k", now);
  test::Require(obj.has_value(), "created key found");
  const cache::PackedString* value = obj.value().StringValue();
  test::Require(value != nullptr, "string pointer exists");
  test::RequireEqual(value->ToString(), "new", "value");
}

CACHE_TEST(GenericUpdateModifies) {
  cache::CacheEngine engine;
  const std::uint64_t now = 1'000'000;
  PutObject(engine, "k", cache::RedisObject::MakeString("old"), {"SET", "k", "old"}, now);

  const bool changed = engine.MutateKey(
      "k",
      [](const cache::RedisObject* existing) -> cache::MutationResult {
        test::Require(existing != nullptr, "has existing");
        return {true, cache::RedisObject::MakeString("new")};
      },
      EmitViews({"SET", "k", "new"}), now);

  test::Require(changed, "modified key changed slot");
  auto obj = test::GetObject(engine, "k", now);
  test::Require(obj.has_value(), "modified key found");
  const cache::PackedString* value = obj.value().StringValue();
  test::Require(value != nullptr, "string pointer exists");
  test::RequireEqual(value->ToString(), "new", "value");
}

CACHE_TEST(GenericUpdateCancels) {
  cache::CacheEngine engine;
  const std::uint64_t now = 1'000'000;
  PutObject(engine, "k", cache::RedisObject::MakeString("v"), {"SET", "k", "v"}, now);
  const std::size_t slot = common::SlotForKey("k");
  const std::size_t before_logs = engine.CopySlotLogsAfter(slot, 0, 10).size();

  const bool changed = engine.MutateKey(
      "k", [](const cache::RedisObject*) -> cache::MutationResult { return {false, std::nullopt}; },
      EmitViews({"SET", "k", "ignored"}), now);

  test::Require(!changed, "not changed");
  const std::size_t after_logs = engine.CopySlotLogsAfter(slot, 0, 10).size();
  test::Require(after_logs == before_logs, "cancel does not append binlog");
}

CACHE_TEST(GenericMutateDeletesExistingKey) {
  cache::CacheEngine engine;
  const std::uint64_t now = 10;
  PutObject(engine, "k", cache::RedisObject::MakeString("v"), {"SET", "k", "v"}, now);

  const bool changed = engine.MutateKey(
      "k", [](const cache::RedisObject*) { return cache::MutationResult{true, std::nullopt}; },
      EmitViews({"CUSTOMDEL", "k"}), now);

  test::Require(changed, "MutateKey delete changes key");
  test::Require(!test::GetObject(engine, "k", now).has_value(), "MutateKey deletes key");
}

CACHE_TEST(GenericMutateNoOpDoesNotAppendLog) {
  cache::CacheEngine engine;
  const std::uint64_t now = 10;

  const bool changed = engine.MutateKey(
      "missing",
      [](const cache::RedisObject*) { return cache::MutationResult{false, std::nullopt}; },
      EmitViews({"NOOP", "missing"}), now);

  test::Require(!changed, "MutateKey no-op reports unchanged");
  test::Require(engine.CopySlotLogsAfter(common::SlotForKey("missing"), 0, 10).empty(),
                "MutateKey no-op does not append binlog");
}

CACHE_TEST(GenericMutateDeleteExpiredKeyIsNoOp) {
  cache::CacheEngine engine;
  const std::uint64_t now = 10;
  PutObject(engine, "k", cache::RedisObject::MakeString("v").WithDeadline(now + 1),
            {"SET", "k", "v"}, now);
  const std::size_t slot = common::SlotForKey("k");
  const std::size_t before_logs = engine.CopySlotLogsAfter(slot, 0, 10).size();

  const bool changed = engine.MutateKey(
      "k",
      [](const cache::RedisObject* existing) {
        test::Require(existing == nullptr, "expired object is not passed to mutator");
        return cache::MutationResult{true, std::nullopt};
      },
      EmitViews({"CUSTOMDEL", "k"}), now + 2);

  test::Require(!changed, "MutateKey delete expired key is unchanged");
  const std::size_t after_logs = engine.CopySlotLogsAfter(slot, 0, 10).size();
  test::Require(after_logs == before_logs, "MutateKey delete expired key does not append binlog");
}
