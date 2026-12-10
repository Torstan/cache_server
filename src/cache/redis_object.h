#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

#include "cache/binlog.h"
#include "immutable_container/adaptive_immutable_tree.h"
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

using HashCompactPolicy = immutable_container::CompactPolicy<>;
using SetCompactPolicy = immutable_container::CompactPolicy<>;
using ZSetCompactPolicy = immutable_container::CompactPolicy<>;

template <typename Value, typename Policy>
using CollectionTree = immutable_container::AdaptiveImmutableTree<
    PackedString, Value, PackedStringLess, AtomicRefCount, Policy>;

using HashValue = ImtMap<PackedString, PackedString, PackedStringLess, AtomicRefCount,
                         CollectionTree<PackedString, HashCompactPolicy>>;
using SetValue = ImtSet<PackedString, PackedStringLess, AtomicRefCount,
                        CollectionTree<immutable_container::UnitValue, SetCompactPolicy>>;
using ZSetValue = ImtMap<PackedString, double, PackedStringLess, AtomicRefCount,
                         CollectionTree<double, ZSetCompactPolicy>>;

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
  RedisObject WithDeadline(std::uint64_t deadline_us) const {
    RedisObject object = *this;
    object.deadline_us_ = deadline_us;
    return object;
  }
  RedisObject ClearDeadline() const { return WithDeadline(0); }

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
    ImtMap<PackedString, RedisObject, std::less<PackedString>, AtomicRefCount>;

}  // namespace cache
