#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "cache/cache_engine.h"
#include "cache/redis_object.h"
#include "common/checked_int.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

namespace command {

inline constexpr const char* kWrongTypeError =
    "WRONGTYPE Operation against a key holding the wrong kind of value";
inline constexpr const char* kSyntaxError = "ERR syntax error";
inline constexpr const char* kIntegerError = "ERR value is not an integer or out of range";
inline constexpr const char* kOverflowError = "ERR increment or decrement would overflow";

template <typename Emit>
inline void EmitCommandLogViews(std::span<const std::string_view> args, Emit&& emit) {
  if (args.empty()) {
    emit(std::span<const std::string_view>{});
    return;
  }
  std::array<char, 32> upper_buf;
  std::string upper_fallback;
  std::string_view cmd_upper;
  if (args[0].size() <= upper_buf.size()) {
    for (std::size_t i = 0; i < args[0].size(); ++i) {
      const unsigned char ch = static_cast<unsigned char>(args[0][i]);
      upper_buf[i] =
          (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : static_cast<char>(ch);
    }
    cmd_upper = std::string_view(upper_buf.data(), args[0].size());
  } else {
    upper_fallback = common::ToUpperAscii(args[0]);
    cmd_upper = upper_fallback;
  }
  if (args.size() <= 16) {
    std::array<std::string_view, 16> views;
    views[0] = cmd_upper;
    for (std::size_t i = 1; i < args.size(); ++i) views[i] = args[i];
    emit(std::span<const std::string_view>(views).first(args.size()));
    return;
  }
  std::vector<std::string_view> views;
  views.reserve(args.size());
  views.push_back(cmd_upper);
  for (std::size_t i = 1; i < args.size(); ++i) views.push_back(args[i]);
  emit(views);
}

template <typename Mutator>
inline bool MutateCommandKey(cache::CacheEngine& engine, std::span<const std::string_view> args,
                             std::uint64_t now_us, Mutator&& mutator) {
  return engine.MutateKey(
      args[1], std::forward<Mutator>(mutator),
      [args](auto&& emit) { EmitCommandLogViews(args, std::forward<decltype(emit)>(emit)); },
      now_us);
}

inline cache::RedisObject WithOptionalDeadline(cache::RedisObject object,
                                               std::uint64_t deadline_us) {
  return deadline_us != 0 ? std::move(object).WithDeadline(deadline_us) : std::move(object);
}

template <typename Getter, typename Fn>
void VisitTyped(cache::CacheEngine& engine, std::string_view key, std::uint64_t now_us,
                Getter getter, std::string* out, Fn&& fn) {
  engine.VisitCollection(key, now_us, getter, [&](const auto* value, bool wrong_type) {
    if (wrong_type) {
      protocol::AppendErrorFast(kWrongTypeError, out);
      return;
    }
    fn(value);
  });
}

template <typename Getter>
void CollectionSize(std::span<const std::string_view> args, cache::CacheEngine& engine,
                    std::uint64_t now_us, Getter getter, std::string* out) {
  VisitTyped(engine, args[1], now_us, getter, out, [out](const auto* col) {
    protocol::AppendIntegerFast(col ? static_cast<std::int64_t>(col->Size()) : 0, out);
  });
}

template <typename Getter>
void CollectionContains(std::span<const std::string_view> args, cache::CacheEngine& engine,
                        std::uint64_t now_us, Getter getter, std::string* out) {
  VisitTyped(engine, args[1], now_us, getter, out, [&](const auto* col) {
    protocol::AppendIntegerFast(col && col->ContainsAs(args[2]) ? 1 : 0, out);
  });
}

// Read-modify-write of a HASH/SET/ZSET that is created empty when the key is
// missing and that `fn` never empties. fn(const Value&) returns the next
// version, or std::nullopt for a no-op (no seq bump, no binlog). The existing
// deadline is carried forward and the client args are logged. Returns false on
// WRONGTYPE without calling `fn`.
template <typename Getter, typename Maker, typename Fn>
bool UpsertCollection(cache::CacheEngine& engine, std::span<const std::string_view> args,
                      std::uint64_t now_us, Getter getter, Maker maker, Fn&& fn) {
  using Value = std::remove_const_t<
      std::remove_pointer_t<std::invoke_result_t<Getter, const cache::RedisObject&>>>;
  static const Value kEmpty;
  bool wrong_type = false;
  MutateCommandKey(engine, args, now_us,
                   [&](const cache::RedisObject* existing) -> cache::MutationResult {
                     const Value* current = &kEmpty;
                     std::uint64_t deadline_us = 0;
                     if (existing != nullptr) {
                       current = ((*existing).*getter)();
                       if (current == nullptr) {
                         wrong_type = true;
                         return {false, std::nullopt};
                       }
                       deadline_us = existing->DeadlineUs();
                     }
                     std::optional<Value> next = fn(*current);
                     if (!next) return {false, std::nullopt};
                     return {true, WithOptionalDeadline(maker(std::move(*next)), deadline_us)};
                   });
  return !wrong_type;
}

template <typename Getter, typename Maker>
void EraseCollectionMembers(std::span<const std::string_view> args, cache::CacheEngine& engine,
                            std::uint64_t now_us, Getter getter, Maker maker, std::string* out) {
  std::int64_t removed = 0;
  bool wrong_type = false;
  MutateCommandKey(
      engine, args, now_us, [&](const cache::RedisObject* existing) -> cache::MutationResult {
        if (existing == nullptr) return {false, std::nullopt};
        const auto* current = ((*existing).*getter)();
        if (current == nullptr) {
          wrong_type = true;
          return {false, std::nullopt};
        }
        auto next = current->EraseBatch(args.begin() + 2, args.end());
        removed = static_cast<std::int64_t>(current->Size() - next.Size());
        if (removed == 0) return {false, std::nullopt};
        if (next.Empty()) return {true, std::nullopt};
        return {true, WithOptionalDeadline(maker(std::move(next)), existing->DeadlineUs())};
      });
  if (wrong_type) {
    protocol::AppendErrorFast(kWrongTypeError, out);
  } else {
    protocol::AppendIntegerFast(removed, out);
  }
}

}  // namespace command
