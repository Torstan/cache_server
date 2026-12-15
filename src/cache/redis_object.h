#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "cache/binlog.h"
#include "immutable_container/immutable_hash_trie.h"
#include "immutable_container/imt_map.h"
#include "immutable_container/imt_set.h"
#include "immutable_container/packed_string.h"
#include "immutable_container/ref_count_policy.h"

namespace cache {

using immutable_container::AtomicRefCount;
using immutable_container::ImtMap;
using immutable_container::ImtSet;
using immutable_container::PackedString;
using immutable_container::PackedStringLess;

struct WriteResult {
  bool changed = false;
  bool created = false;
  std::uint64_t seq = 0;
};

using HashCollectionPolicy = immutable_container::HashTriePolicy<128, 4096, 3, 32, 2048>;
using SetCollectionPolicy = immutable_container::HashTriePolicy<128, 4096, 3, 32, 2048>;
using ZSetCollectionPolicy = immutable_container::HashTriePolicy<128, 4096, 3, 32, 2048>;

template <typename Value, typename Policy>
using CollectionBackend = immutable_container::AdaptiveImmutableHash<Value, AtomicRefCount, Policy>;

using HashValue = ImtMap<PackedString, PackedString, PackedStringLess, AtomicRefCount,
                         CollectionBackend<PackedString, HashCollectionPolicy>>;
using SetValue = ImtSet<PackedString, PackedStringLess, AtomicRefCount,
                        CollectionBackend<immutable_container::UnitValue, SetCollectionPolicy>>;
using ZSetValue = ImtMap<PackedString, double, PackedStringLess, AtomicRefCount,
                         CollectionBackend<double, ZSetCollectionPolicy>>;

enum class RedisObjectType : std::uint8_t { kString, kHash, kSet, kZSet };

class RedisObject {
 public:
  RedisObject() = default;

  static RedisObject MakeString(std::string_view value) { return RedisObject(PackedString(value)); }
  static RedisObject MakeHash(HashValue value) { return RedisObject(std::move(value)); }
  static RedisObject MakeSet(SetValue value) { return RedisObject(std::move(value)); }
  static RedisObject MakeZSet(ZSetValue value) { return RedisObject(std::move(value)); }

  RedisObjectType Type() const noexcept { return static_cast<RedisObjectType>(value_.index()); }
  bool IsExpired(std::uint64_t now_us) const { return deadline_us_ != 0 && now_us >= deadline_us_; }
  std::uint64_t DeadlineUs() const { return deadline_us_; }
  RedisObject WithDeadline(std::uint64_t deadline_us) const& {
    RedisObject object = *this;
    object.deadline_us_ = deadline_us;
    return object;
  }
  RedisObject WithDeadline(std::uint64_t deadline_us) && noexcept {
    deadline_us_ = deadline_us;
    return std::move(*this);
  }

  const PackedString* StringValue() const { return std::get_if<PackedString>(&value_); }
  const HashValue* Hash() const { return std::get_if<HashValue>(&value_); }
  const SetValue* Set() const { return std::get_if<SetValue>(&value_); }
  const ZSetValue* ZSet() const { return std::get_if<ZSetValue>(&value_); }

 private:
  using ValueVariant = std::variant<PackedString, HashValue, SetValue, ZSetValue>;
  static_assert(
      std::is_same_v<std::variant_alternative_t<static_cast<std::size_t>(RedisObjectType::kString),
                                                ValueVariant>,
                     PackedString>);
  static_assert(std::is_same_v<std::variant_alternative_t<
                                   static_cast<std::size_t>(RedisObjectType::kHash), ValueVariant>,
                               HashValue>);
  static_assert(
      std::is_same_v<
          std::variant_alternative_t<static_cast<std::size_t>(RedisObjectType::kSet), ValueVariant>,
          SetValue>);
  static_assert(std::is_same_v<std::variant_alternative_t<
                                   static_cast<std::size_t>(RedisObjectType::kZSet), ValueVariant>,
                               ZSetValue>);
  static_assert(std::is_nothrow_move_constructible_v<PackedString> &&
                    std::is_nothrow_move_constructible_v<HashValue> &&
                    std::is_nothrow_move_constructible_v<SetValue> &&
                    std::is_nothrow_move_constructible_v<ZSetValue>,
                "All alternatives must be nothrow-movable so ValueVariant is never valueless");

  explicit RedisObject(ValueVariant value) noexcept : value_(std::move(value)) {}

  std::uint64_t deadline_us_ = 0;
  ValueVariant value_;
};

static_assert(sizeof(RedisObject) == 32,
              "RedisObject derives Type() from ValueVariant without an extra tag field");

struct MutationResult {
  bool changed = false;
  std::optional<RedisObject> object = std::nullopt;
  // Operations such as SPOP determine the replay arguments inside the lock.
  std::optional<BinlogRecord> record = std::nullopt;
};

using ObjectMap = ImtMap<PackedString, RedisObject, PackedStringLess, AtomicRefCount>;

}  // namespace cache
