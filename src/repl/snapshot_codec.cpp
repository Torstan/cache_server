#include "repl/snapshot_codec.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/parse_utils.h"
#include "protocol/resp_codec.h"
#include "repl/repl_frame.h"

namespace repl {
namespace {

constexpr std::string_view kMagic = "CACHE.SNAPSHOT.V1";
constexpr std::size_t kMaxSnapshotElements = 1'000'000;

template <typename Collection, typename Item, typename Collect, typename PackItem>
void PackOrdered(const Collection& col, Collect&& collect, PackItem&& pack_item) {
  if (col.IsCompact()) {
    col.ForEachView([&](auto&&... args) { pack_item(collect(args...)); });
    return;
  }
  std::vector<Item> items;
  items.reserve(col.Size());
  col.ForEachView([&](auto&&... args) { items.push_back(collect(args...)); });
  if constexpr (std::is_same_v<Item, std::string_view>) {
    std::ranges::sort(items);
  } else {
    std::ranges::sort(items, {}, &Item::first);
  }
  for (const Item& item : items) pack_item(item);
}

}  // namespace

std::string EncodeSnapshotPayload(const cache::ObjectMap& map) {
  std::size_t object_count = 0;
  std::size_t elements = 2;
  // A write started before expiry may commit after this snapshot. Preserve
  // its input until the primary commits a deletion; replica reads enforce TTL.
  map.ForEach([&](const cache::PackedString&, const cache::RedisObject& object) {
    ++object_count;
    elements += 4;
    switch (object.Type()) {
      case cache::RedisObjectType::kString:
        elements += 1;
        break;
      case cache::RedisObjectType::kHash:
        elements += object.Hash()->Size() * 2;
        break;
      case cache::RedisObjectType::kSet:
        elements += object.Set()->Size();
        break;
      case cache::RedisObjectType::kZSet:
        elements += object.ZSet()->Size() * 2;
        break;
    }
  });

  std::string out;
  protocol::AppendArrayHeaderFast(elements, &out);
  protocol::AppendBulkStringFast(kMagic, &out);
  PackUintBulk(object_count, &out);
  map.ForEach([&](const cache::PackedString& key, const cache::RedisObject& object) {
    protocol::AppendBulkStringFast(key.View(), &out);
    PackUintBulk(object.DeadlineUs(), &out);
    switch (object.Type()) {
      case cache::RedisObjectType::kString: {
        const auto* str = object.StringValue();
        protocol::AppendBulkStringFast("string", &out);
        protocol::AppendBulkStringFast("1", &out);
        protocol::AppendBulkStringFast(str != nullptr ? str->View() : std::string_view{}, &out);
        break;
      }
      case cache::RedisObjectType::kHash: {
        const auto* hash = object.Hash();
        protocol::AppendBulkStringFast("hash", &out);
        PackUintBulk(hash->Size() * 2, &out);
        PackOrdered<cache::HashValue, std::pair<std::string_view, std::string_view>>(
            *hash, [](std::string_view f, std::string_view v) { return std::pair{f, v}; },
            [&](const auto& item) {
              protocol::AppendBulkStringFast(item.first, &out);
              protocol::AppendBulkStringFast(item.second, &out);
            });
        break;
      }
      case cache::RedisObjectType::kSet: {
        const auto* set = object.Set();
        protocol::AppendBulkStringFast("set", &out);
        PackUintBulk(set->Size(), &out);
        PackOrdered<cache::SetValue, std::string_view>(
            *set, [](std::string_view m) { return m; },
            [&](std::string_view m) { protocol::AppendBulkStringFast(m, &out); });
        break;
      }
      case cache::RedisObjectType::kZSet: {
        const auto* zset = object.ZSet();
        protocol::AppendBulkStringFast("zset", &out);
        PackUintBulk(zset->Size() * 2, &out);
        std::array<char, 64> score_buf;
        PackOrdered<cache::ZSetValue, std::pair<std::string_view, double>>(
            *zset, [](std::string_view m, double s) { return std::pair{m, s}; },
            [&](const auto& item) {
              protocol::AppendBulkStringFast(item.first, &out);
              protocol::AppendBulkStringFast(common::FormatDoubleToBuffer(item.second, score_buf),
                                             &out);
            });
        break;
      }
    }
  });
  return out;
}

std::optional<cache::ObjectMap> DecodeSnapshotPayload(std::string_view payload) {
  std::vector<std::string_view> elems;
  const std::size_t max_elems = std::max<std::size_t>(kMaxSnapshotElements, payload.size() / 6);
  const auto parsed = protocol::UnpackBulkArray(
      payload, &elems,
      redis::RespLimits{
          .max_bulk_bytes = payload.size(), .max_array_elements = max_elems, .max_depth = 1});
  if (parsed.status != redis::RespStatus::kOk || parsed.consumed != payload.size() ||
      elems.size() < 2 || elems[0] != kMagic) {
    return std::nullopt;
  }
  std::uint64_t object_count = 0;
  if (!common::ParseUint64(elems[1], &object_count)) return std::nullopt;

  cache::ObjectMap map;
  std::size_t index = 2;
  for (std::uint64_t object_index = 0; object_index < object_count; ++object_index) {
    if (index + 4 > elems.size()) return std::nullopt;
    const std::string_view key = elems[index++];
    std::uint64_t deadline = 0;
    if (!common::ParseUint64(elems[index++], &deadline)) return std::nullopt;
    const std::string_view type = elems[index++];
    std::uint64_t field_count = 0;
    const std::string_view field_count_sv = elems[index++];
    if (!common::ParseUint64(field_count_sv, &field_count) || field_count > elems.size() - index) {
      return std::nullopt;
    }
    const std::size_t fields_base = index;
    index += static_cast<std::size_t>(field_count);

    cache::RedisObject object;
    if (type == "string") {
      if (field_count != 1) return std::nullopt;
      object = cache::RedisObject::MakeString(elems[fields_base]);
    } else if (type == "hash") {
      if ((field_count % 2) != 0) return std::nullopt;
      object = cache::RedisObject::MakeHash(cache::HashValue::FromEntryViews(
          static_cast<std::size_t>(field_count / 2), [&](std::size_t i) {
            return std::pair{elems[fields_base + 2 * i], elems[fields_base + 2 * i + 1]};
          }));
    } else if (type == "set") {
      object = cache::RedisObject::MakeSet(
          cache::SetValue::FromKeyViews(static_cast<std::size_t>(field_count),
                                        [&](std::size_t i) { return elems[fields_base + i]; }));
    } else if (type == "zset") {
      if ((field_count % 2) != 0) return std::nullopt;
      std::vector<double> scores(static_cast<std::size_t>(field_count / 2));
      for (std::size_t i = 0; i < scores.size(); ++i) {
        if (!common::ParseRedisDouble(elems[fields_base + 2 * i + 1], &scores[i])) {
          return std::nullopt;
        }
      }
      object = cache::RedisObject::MakeZSet(cache::ZSetValue::FromEntryViews(
          scores.size(),
          [&](std::size_t i) { return std::pair{elems[fields_base + 2 * i], scores[i]}; }));
    } else {
      return std::nullopt;
    }
    if (deadline != 0) object = std::move(object).WithDeadline(deadline);
    map = map.SetAs(key, std::move(object));
  }
  if (index != elems.size()) return std::nullopt;
  return map;
}

}  // namespace repl
