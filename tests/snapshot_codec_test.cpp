#include "repl/snapshot_codec.h"

#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>

#include "cache/redis_object.h"
#include "common/parse_utils.h"
#include "redis/resp.h"
#include "test_harness.h"

namespace {

cache::ObjectMap MapWithValues() {
  cache::ObjectMap map;
  map = map.Set(cache::PackedString("str"),
                cache::RedisObject::MakeString("value").WithDeadline(5000));

  cache::HashValue hash;
  hash = hash.Set(cache::PackedString("field"), cache::PackedString("hvalue"));
  map = map.Set(cache::PackedString("hash"), cache::RedisObject::MakeHash(hash));

  cache::SetValue set;
  set = set.Add(cache::PackedString("member"));
  map = map.Set(cache::PackedString("set"), cache::RedisObject::MakeSet(set));

  cache::ZSetValue zset;
  zset = zset.SetView("zmember", 1.5);
  map = map.Set(cache::PackedString("zset"), cache::RedisObject::MakeZSet(zset));
  return map;
}

}  // namespace

CACHE_TEST(SnapshotCodecRoundTripsAllObjectTypes) {
  std::string payload = repl::EncodeSnapshotPayload(MapWithValues());

  auto decoded = repl::DecodeSnapshotPayload(payload);
  test::Require(decoded.has_value(), "snapshot payload decodes");

  const cache::RedisObject* str = decoded->Find(cache::PackedString("str"));
  test::Require(str != nullptr && str->StringValue() != nullptr, "string key decoded");
  test::Require(str->DeadlineUs() == 5000, "deadline preserved");
  test::RequireEqual(str->StringValue()->ToString(), "value", "string value");

  const cache::RedisObject* hash = decoded->Find(cache::PackedString("hash"));
  test::Require(hash != nullptr && hash->Hash() != nullptr, "hash key decoded");
  test::Require(hash->Hash()->FindView(std::string_view("field")) == "hvalue", "hash field value");

  const cache::RedisObject* set = decoded->Find(cache::PackedString("set"));
  test::Require(set != nullptr && set->Set() != nullptr, "set key decoded");
  test::Require(set->Set()->Contains(cache::PackedString("member")), "set member decoded");

  const cache::RedisObject* zset = decoded->Find(cache::PackedString("zset"));
  test::Require(zset != nullptr && zset->ZSet() != nullptr, "zset key decoded");
  const double* score = zset->ZSet()->FindAs("zmember");
  test::Require(score != nullptr && *score == 1.5, "zset score decoded");
}

CACHE_TEST(SnapshotCodecPreservesExpiredObjectsForSubsequentReplay) {
  cache::ObjectMap map;
  map = map.Set(cache::PackedString("expired"),
                cache::RedisObject::MakeString("old").WithDeadline(1000));
  map = map.Set(cache::PackedString("live"),
                cache::RedisObject::MakeString("new").WithDeadline(3000));

  std::string payload = repl::EncodeSnapshotPayload(map);
  auto decoded = repl::DecodeSnapshotPayload(payload);
  test::Require(decoded.has_value(), "snapshot payload decodes");
  const auto* expired = decoded->Find(cache::PackedString("expired"));
  test::Require(expired != nullptr && expired->IsExpired(2000),
                "stored object and expiry survive the snapshot");
  test::Require(decoded->Find(cache::PackedString("live")) != nullptr, "live object retained");
}

CACHE_TEST(SnapshotCodecRejectsMalformedPayload) {
  auto decoded = repl::DecodeSnapshotPayload("not-resp");
  test::Require(!decoded.has_value(), "malformed payload rejected");
}

CACHE_TEST(SnapshotV1CanonicalizesUnsortedDuplicateCollectionsAtEitherSize) {
  auto wire = [](std::initializer_list<std::string_view> fields) {
    std::string payload;
    redis::PackArrayHeader(fields.size(), &payload);
    for (auto field : fields) redis::PackBulkString(field, &payload);
    return payload;
  };
  const std::string_view binary("b\0\xff", 3);
  for (std::size_t length : {std::size_t{1}, std::size_t{5000}}) {
    const std::string member(length, 'a');
    const auto legacy = wire({"CACHE.SNAPSHOT.V1",
                              "3",
                              "z",
                              "0",
                              "zset",
                              "6",
                              binary,
                              "-1",
                              member,
                              "1.5",
                              binary,
                              "2",
                              "s",
                              "0",
                              "set",
                              "3",
                              binary,
                              member,
                              binary,
                              "h",
                              "5000",
                              "hash",
                              "6",
                              binary,
                              "first",
                              member,
                              "",
                              binary,
                              "last"});
    const auto expected = wire({"CACHE.SNAPSHOT.V1",
                                "3",
                                "h",
                                "5000",
                                "hash",
                                "4",
                                member,
                                "",
                                binary,
                                "last",
                                "s",
                                "0",
                                "set",
                                "2",
                                member,
                                binary,
                                "z",
                                "0",
                                "zset",
                                "4",
                                member,
                                "1.5",
                                binary,
                                "2"});
    for (auto input : {legacy, expected}) {
      auto decoded = repl::DecodeSnapshotPayload(input);
      test::Require(decoded.has_value(), "accept canonical and unsorted duplicate V1 entries");
      std::fill(input.begin(), input.end(), '#');
      test::RequireEqual(repl::EncodeSnapshotPayload(*decoded), expected,
                         "both representations own canonical V1 entries after decoding");
    }
  }
}

CACHE_TEST(SnapshotPreservesScientificNotationZSetScores) {
  cache::ZSetValue zset;
  zset = zset.SetView("big", 1.5e20);
  zset = zset.SetView("small", 1.5e-10);
  zset = zset.SetView("huge", 1.25e100);
  cache::ObjectMap map;
  map = map.Set("z", cache::RedisObject::MakeZSet(zset));
  const auto decoded = repl::DecodeSnapshotPayload(repl::EncodeSnapshotPayload(map));
  test::Require(decoded.has_value(), "scientific scores decode");
  const auto* obj = decoded->Find("z");
  test::Require(obj != nullptr && obj->ZSet() != nullptr, "zset present");
  const double* big = obj->ZSet()->FindAs("big");
  const double* small = obj->ZSet()->FindAs("small");
  const double* huge = obj->ZSet()->FindAs("huge");
  test::Require(big != nullptr && *big == 1.5e20, "1.5e20 preserved");
  test::Require(small != nullptr && *small == 1.5e-10, "1.5e-10 preserved");
  test::Require(huge != nullptr && *huge == 1.25e100, "1.25e100 preserved");
}

CACHE_TEST(SnapshotCodecDecodesMoreThanOneMillionElements) {
  constexpr std::size_t kMembers = 1'000'000;
  std::string payload;
  payload.reserve(kMembers * 7 + 128);
  redis::PackArrayHeader(kMembers + 6, &payload);
  redis::PackBulkString("CACHE.SNAPSHOT.V1", &payload);
  redis::PackBulkString("1", &payload);
  redis::PackBulkString("bigset", &payload);
  redis::PackBulkString("0", &payload);
  redis::PackBulkString("set", &payload);
  redis::PackBulkString("1000000", &payload);
  for (std::size_t i = 0; i < kMembers; ++i) {
    payload.append("$1\r\na\r\n", 7);
  }
  const auto decoded = repl::DecodeSnapshotPayload(payload);
  test::Require(decoded.has_value(), "snapshot with >1M RESP elements decodes");
  const auto* obj = decoded->Find("bigset");
  test::Require(obj != nullptr && obj->Set() != nullptr && obj->Set()->Contains("a"),
                "decoded >1M-element set preserves member");
}
