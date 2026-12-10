#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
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

template <typename T>
struct ReadResult {
  Status status = Status::kNotFound;
  T value{};
};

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
  static RedisObject MakeString(std::string_view value);
  static RedisObject MakeHash(HashValue value);
  static RedisObject MakeSet(SetValue value);
  static RedisObject MakeZSet(ZSetValue value);

  RedisObjectType Type() const;
  bool IsExpired(std::uint64_t now_us) const;
  std::uint64_t DeadlineUs() const;
  RedisObject WithDeadline(std::uint64_t deadline_us) const;
  RedisObject ClearDeadline() const;

  const PackedString* StringValue() const;
  const HashValue* Hash() const;
  const SetValue* Set() const;
  const ZSetValue* ZSet() const;

 private:
  RedisObjectType type_ = RedisObjectType::kString;
  std::uint64_t deadline_us_ = 0;
  std::variant<PackedString, HashValue, SetValue, ZSetValue> value_;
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
