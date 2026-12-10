#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/binlog.h"
#include "cache/cache_engine.h"
#include "cache/redis_object.h"
#include "common/parse_utils.h"
#include "protocol/response.h"

namespace command {

inline constexpr const char* kWrongTypeError =
    "WRONGTYPE Operation against a key holding the wrong kind of value";
inline constexpr const char* kSyntaxError = "ERR syntax error";
inline constexpr const char* kIntegerError =
    "ERR value is not an integer or out of range";
inline constexpr const char* kOverflowError =
    "ERR increment or decrement would overflow";

inline cache::BinlogRecord MakeRecord(const std::vector<std::string_view>& args) {
  cache::BinlogRecord record;
  if (args.empty()) return record;
  record.args.reserve(args.size());
  record.args.push_back(common::ToUpperAscii(args[0]));
  for (std::size_t i = 1; i < args.size(); ++i) record.args.emplace_back(args[i]);
  return record;
}

inline cache::RedisObject WithOptionalDeadline(cache::RedisObject object,
                                               std::uint64_t deadline_us) {
  return deadline_us != 0 ? std::move(object).WithDeadline(deadline_us)
                          : std::move(object);
}

inline bool CheckedAddInt64(std::int64_t left, std::int64_t right,
                            std::int64_t* out) {
  if ((right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) ||
      (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right)) {
    return false;
  }
  *out = left + right;
  return true;
}

template <cache::RedisObjectType Expected, typename Getter, typename Fn>
protocol::Response ReadTyped(cache::CacheEngine& engine, std::string_view key,
                             std::uint64_t now_us, Getter getter, Fn&& fn) {
  const auto obj = engine.Get(key, now_us);
  if (!obj) return fn(static_cast<decltype(((*obj).*getter)())>(nullptr));
  const auto* value = ((*obj).*getter)();
  if (obj->Type() != Expected || value == nullptr) {
    return protocol::Response::Error(kWrongTypeError);
  }
  return fn(value);
}

template <cache::RedisObjectType Expected, typename Getter>
protocol::Response CollectionSize(const std::vector<std::string_view>& args,
                                  cache::CacheEngine& engine,
                                  std::uint64_t now_us, Getter getter) {
  return ReadTyped<Expected>(engine, args[1], now_us, getter, [](const auto* col) {
    return protocol::Response::Integer(col ? static_cast<std::int64_t>(col->Size()) : 0);
  });
}

template <cache::RedisObjectType Expected, typename Getter>
protocol::Response CollectionContains(const std::vector<std::string_view>& args,
                                      cache::CacheEngine& engine,
                                      std::uint64_t now_us, Getter getter) {
  return ReadTyped<Expected>(engine, args[1], now_us, getter, [&](const auto* col) {
    return protocol::Response::Integer(col && col->ContainsAs(args[2]) ? 1 : 0);
  });
}

template <typename Value, cache::RedisObjectType Expected, typename Getter>
const Value* CurrentOrEmpty(const cache::RedisObject* existing, Getter getter,
                            std::uint64_t* deadline_us) {
  static const Value kEmpty;
  if (existing == nullptr) return &kEmpty;
  const Value* current = ((*existing).*getter)();
  if (existing->Type() != Expected || current == nullptr) return nullptr;
  *deadline_us = existing->DeadlineUs();
  return current;
}

template <cache::RedisObjectType Expected, typename Getter, typename Maker>
protocol::Response EraseCollectionMembers(
    const std::vector<std::string_view>& args, cache::CacheEngine& engine,
    std::uint64_t now_us, Getter getter, Maker maker) {
  std::int64_t removed = 0;
  bool wrong_type = false;
  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        if (existing == nullptr) return {false, std::nullopt};
        const auto* current = ((*existing).*getter)();
        if (existing->Type() != Expected || current == nullptr) {
          wrong_type = true;
          return {false, std::nullopt};
        }
        auto next = current->EraseBatch(args.begin() + 2, args.end());
        removed = static_cast<std::int64_t>(current->Size() - next.Size());
        if (removed == 0) return {false, std::nullopt};
        if (next.Empty()) return {true, std::nullopt};
        return {true, WithOptionalDeadline(maker(std::move(next)), existing->DeadlineUs())};
      },
      [&]() { return MakeRecord(args); }, now_us);
  return wrong_type ? protocol::Response::Error(kWrongTypeError)
                    : protocol::Response::Integer(removed);
}

}  // namespace command
