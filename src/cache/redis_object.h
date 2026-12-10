#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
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

enum class Status { kOk, kNotFound, kWrongType, kInvalidArgument };

struct WriteResult {
  Status status = Status::kOk;
  bool changed = false;
  bool created = false;
  std::uint64_t seq = 0;
};

using HashCollectionPolicy = immutable_container::HashTriePolicy<128, 4096, 3, 32, 2048>;
using SetCollectionPolicy = immutable_container::HashTriePolicy<128, 4096, 3, 32, 2048>;
using ZSetCollectionPolicy = immutable_container::HashTriePolicy<128, 4096, 3, 32, 2048>;

template <typename Value, typename Policy>
using CollectionBackend =
    immutable_container::AdaptiveImmutableHash<Value, AtomicRefCount, Policy>;

using HashValue = ImtMap<PackedString, PackedString, PackedStringLess, AtomicRefCount,
                         CollectionBackend<PackedString, HashCollectionPolicy>>;
using SetValue = ImtSet<PackedString, PackedStringLess, AtomicRefCount,
                        CollectionBackend<immutable_container::UnitValue, SetCollectionPolicy>>;
using ZSetValue = ImtMap<PackedString, double, PackedStringLess, AtomicRefCount,
                         CollectionBackend<double, ZSetCollectionPolicy>>;

enum class RedisObjectType { kString, kHash, kSet, kZSet };

class RedisObject {
 public:
  RedisObject() = default;

  static RedisObject MakeString(std::string_view value) {
    return RedisObject(RedisObjectType::kString, PackedString(value));
  }
  static RedisObject MakeHash(HashValue value) {
    return RedisObject(RedisObjectType::kHash, std::move(value));
  }
  static RedisObject MakeSet(SetValue value) {
    return RedisObject(RedisObjectType::kSet, std::move(value));
  }
  static RedisObject MakeZSet(ZSetValue value) {
    return RedisObject(RedisObjectType::kZSet, std::move(value));
  }

  RedisObjectType Type() const { return type_; }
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
  RedisObject ClearDeadline() const& { return WithDeadline(0); }
  RedisObject ClearDeadline() && noexcept { return std::move(*this).WithDeadline(0); }

  const PackedString* StringValue() const { return std::get_if<PackedString>(&value_); }
  const HashValue* Hash() const { return std::get_if<HashValue>(&value_); }
  const SetValue* Set() const { return std::get_if<SetValue>(&value_); }
  const ZSetValue* ZSet() const { return std::get_if<ZSetValue>(&value_); }

 private:
  using ValueVariant = std::variant<PackedString, HashValue, SetValue, ZSetValue>;
  RedisObject(RedisObjectType type, ValueVariant value)
      : type_(type), value_(std::move(value)) {}

  RedisObjectType type_ = RedisObjectType::kString;
  std::uint64_t deadline_us_ = 0;
  ValueVariant value_;
};

static_assert(sizeof(RedisObject) == 40, "Collection handles must fit the existing RedisObject");

struct MutationResult {
  bool changed = false;
  std::optional<RedisObject> object;
  // Operations such as SPOP determine the replay arguments inside the lock.
  std::optional<BinlogRecord> record;
};

using ObjectMap =
    ImtMap<PackedString, RedisObject, PackedStringLess, AtomicRefCount>;

}  // namespace cache
