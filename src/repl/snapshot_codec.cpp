#include "repl/snapshot_codec.h"

#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/parse_utils.h"
#include "protocol/resp_codec.h"
#include "redis/resp.h"

namespace repl {
namespace {

constexpr std::string_view kMagic = "CACHE.SNAPSHOT.V1";
constexpr std::size_t kMaxSnapshotElements = 1'000'000;

void PackUint(std::uint64_t value, std::string* out) {
  char buf[32];
  auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
  (void)ec;
  redis::PackBulkString(std::string_view(buf, static_cast<std::size_t>(ptr - buf)), out);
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
  redis::PackArrayHeader(elements, &out);
  redis::PackBulkString(kMagic, &out);
  PackUint(object_count, &out);
  map.ForEach([&](const cache::PackedString& key, const cache::RedisObject& object) {
    redis::PackBulkString(key.View(), &out);
    PackUint(object.DeadlineUs(), &out);
    switch (object.Type()) {
      case cache::RedisObjectType::kString:
        redis::PackBulkString("string", &out);
        redis::PackBulkString("1", &out);
        redis::PackBulkString(object.StringValue()->View(), &out);
        break;
      case cache::RedisObjectType::kHash: {
        const auto* hash = object.Hash();
        redis::PackBulkString("hash", &out);
        PackUint(hash->Size() * 2, &out);
        if (hash->IsCompact()) {
          hash->ForEachView([&](std::string_view field, std::string_view value) {
            redis::PackBulkString(field, &out);
            redis::PackBulkString(value, &out);
          });
        } else {
          std::vector<std::pair<std::string_view, std::string_view>> items;
          items.reserve(hash->Size());
          hash->ForEachView([&](std::string_view field, std::string_view value) {
            items.emplace_back(field, value);
          });
          std::sort(items.begin(), items.end(),
                    [](const auto& a, const auto& b) { return a.first < b.first; });
          for (const auto& [field, value] : items) {
            redis::PackBulkString(field, &out);
            redis::PackBulkString(value, &out);
          }
        }
        break;
      }
      case cache::RedisObjectType::kSet: {
        const auto* set = object.Set();
        redis::PackBulkString("set", &out);
        PackUint(set->Size(), &out);
        if (set->IsCompact()) {
          set->ForEachView([&](std::string_view member) {
            redis::PackBulkString(member, &out);
          });
        } else {
          std::vector<std::string_view> members;
          members.reserve(set->Size());
          set->ForEachView([&](std::string_view member) { members.push_back(member); });
          std::sort(members.begin(), members.end());
          for (std::string_view member : members) redis::PackBulkString(member, &out);
        }
        break;
      }
      case cache::RedisObjectType::kZSet: {
        const auto* zset = object.ZSet();
        redis::PackBulkString("zset", &out);
        PackUint(zset->Size() * 2, &out);
        if (zset->IsCompact()) {
          zset->ForEachView([&](std::string_view member, double score) {
            redis::PackBulkString(member, &out);
            redis::PackBulkString(common::FormatDouble(score), &out);
          });
        } else {
          std::vector<std::pair<std::string_view, double>> items;
          items.reserve(zset->Size());
          zset->ForEachView([&](std::string_view member, double score) {
            items.emplace_back(member, score);
          });
          std::sort(items.begin(), items.end(),
                    [](const auto& a, const auto& b) { return a.first < b.first; });
          for (const auto& [member, score] : items) {
            redis::PackBulkString(member, &out);
            redis::PackBulkString(common::FormatDouble(score), &out);
          }
        }
        break;
      }
    }
  });
  return out;
}

std::optional<cache::ObjectMap> DecodeSnapshotPayload(std::string_view payload) {
  std::vector<redis::RespValue> scratch;
  redis::RespLimits limits{payload.size(), kMaxSnapshotElements, 1};
  const auto parsed = protocol::UnpackBulkArray(payload, &scratch, limits);
  if (parsed.status != redis::RespStatus::kOk || parsed.consumed != payload.size() ||
      parsed.count < 2 || parsed.elements[0].text != kMagic) {
    return std::nullopt;
  }
  std::uint64_t object_count = 0;
  if (!common::ParseUint64(parsed.elements[1].text, &object_count)) {
    return std::nullopt;
  }

  cache::ObjectMap map;
  std::size_t index = 2;
  for (std::uint64_t object_index = 0; object_index < object_count; ++object_index) {
    if (index + 4 > parsed.count) return std::nullopt;
    const std::string_view key = parsed.elements[index++].text;
    std::uint64_t deadline = 0;
    if (!common::ParseUint64(parsed.elements[index++].text, &deadline)) return std::nullopt;
    const std::string_view type = parsed.elements[index++].text;
    std::uint64_t field_count = 0;
    if (!common::ParseUint64(parsed.elements[index++].text, &field_count) ||
        field_count > parsed.count - index) {
      return std::nullopt;
    }
    const auto* fields = parsed.elements + index;
    index += static_cast<std::size_t>(field_count);

    cache::RedisObject object;
    if (type == "string") {
      if (field_count != 1) return std::nullopt;
      object = cache::RedisObject::MakeString(fields[0].text);
    } else if (type == "hash") {
      if ((field_count % 2) != 0) return std::nullopt;
      object = cache::RedisObject::MakeHash(cache::HashValue::FromEntryViews(
          static_cast<std::size_t>(field_count / 2), [&](std::size_t i) {
            return std::pair{fields[2 * i].text, fields[2 * i + 1].text};
          }));
    } else if (type == "set") {
      object = cache::RedisObject::MakeSet(cache::SetValue::FromKeyViews(
          static_cast<std::size_t>(field_count), [&](std::size_t i) { return fields[i].text; }));
    } else if (type == "zset") {
      if ((field_count % 2) != 0) return std::nullopt;
      std::vector<double> scores(static_cast<std::size_t>(field_count / 2));
      for (std::size_t i = 0; i < scores.size(); ++i) {
        if (!common::ParseFiniteDouble(fields[2 * i + 1].text, &scores[i])) {
          return std::nullopt;
        }
      }
      object = cache::RedisObject::MakeZSet(cache::ZSetValue::FromEntryViews(
          scores.size(), [&](std::size_t i) { return std::pair{fields[2 * i].text, scores[i]}; }));
    } else {
      return std::nullopt;
    }
    if (deadline != 0) object = std::move(object).WithDeadline(deadline);
    map = map.SetAs(key, std::move(object));
  }
  if (index != parsed.count) return std::nullopt;
  return map;
}

}  // namespace repl
