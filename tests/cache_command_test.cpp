#include <algorithm>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "cache/binlog.h"
#include "cache/cache_engine.h"
#include "command/command_dispatcher.h"
#include "repl/snapshot_codec.h"
#include "resp_test_utils.h"
#include "test_harness.h"

namespace {

using test::Exec;
using test::RequireInteger;
using test::RequireSimpleString;
using test::RequireType;

void RequireBulk(const test::Response& response, std::string_view expected,
                 std::string_view message) {
  RequireType(response, test::ResponseType::kBulkString, message);
  test::RequireEqual(response.text, expected, message);
}

void RequireNullBulk(const test::Response& response, std::string_view message) {
  RequireType(response, test::ResponseType::kNullBulkString, message);
}

void RequireErrorContaining(const test::Response& response, std::string_view expected,
                            std::string_view message) {
  RequireType(response, test::ResponseType::kError, message);
  test::Require(response.text.find(expected) != std::string::npos, message);
}

void RequireArrayTexts(const test::Response& response,
                       std::initializer_list<std::string_view> expected, std::string_view message) {
  RequireType(response, test::ResponseType::kArray, message);
  test::Require(response.elements.size() == expected.size(), message);
  std::size_t index = 0;
  for (std::string_view text : expected) {
    const test::Response& element = response.elements[index++];
    RequireType(element, test::ResponseType::kBulkString, message);
    test::RequireEqual(element.text, text, message);
  }
}

void RequireArrayIntegers(const test::Response& response,
                          std::initializer_list<std::int64_t> expected, std::string_view message) {
  RequireType(response, test::ResponseType::kArray, message);
  test::Require(response.elements.size() == expected.size(), message);
  std::size_t index = 0;
  for (std::int64_t value : expected) {
    const test::Response& element = response.elements[index++];
    RequireType(element, test::ResponseType::kInteger, message);
    test::Require(element.integer == value, message);
  }
}

bool ArrayHasBulkText(const test::Response& response, std::string_view expected) {
  if (response.type != test::ResponseType::kArray) {
    return false;
  }
  return std::any_of(
      response.elements.begin(), response.elements.end(), [&](const test::Response& element) {
        return element.type == test::ResponseType::kBulkString && element.text == expected;
      });
}

bool SlotHasLogCommand(cache::CacheEngine& engine, std::string_view key, std::string_view command) {
  auto records = engine.CopySlotLogsAfter(common::SlotForKey(key), 0, 100);
  return std::any_of(records.begin(), records.end(), [&](const cache::BinlogRecord& record) {
    return !record.args.empty() && record.args[0] == command;
  });
}

}  // namespace

CACHE_TEST(StringAndKeyCommandsMatchRedisSubset) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 1'000'000;

  auto set_response = Exec(dispatcher, engine, now_us, {"SET", "k", "v"});
  RequireType(set_response, test::ResponseType::kSimpleString, "SET returns a simple string");
  test::RequireEqual(set_response.text, "OK", "SET returns OK");

  auto get_response = Exec(dispatcher, engine, now_us, {"GET", "k"});
  RequireType(get_response, test::ResponseType::kBulkString, "GET returns a bulk string");
  test::RequireEqual(get_response.text, "v", "GET returns value");

  auto ttl_no_expire_response = Exec(dispatcher, engine, now_us, {"TTL", "k"});
  RequireType(ttl_no_expire_response, test::ResponseType::kInteger, "TTL returns an integer");
  test::Require(ttl_no_expire_response.integer == -1, "TTL without expire returns -1");

  auto ttl_missing_response = Exec(dispatcher, engine, now_us, {"TTL", "missing"});
  RequireType(ttl_missing_response, test::ResponseType::kInteger,
              "TTL missing key returns an integer");
  test::Require(ttl_missing_response.integer == -2, "TTL missing key returns -2");

  auto expire_response = Exec(dispatcher, engine, now_us, {"EXPIRE", "k", "2"});
  RequireType(expire_response, test::ResponseType::kInteger, "EXPIRE returns an integer");
  test::Require(expire_response.integer == 1, "EXPIRE existing key returns 1");

  auto ttl_response = Exec(dispatcher, engine, now_us + 500'000, {"TTL", "k"});
  RequireType(ttl_response, test::ResponseType::kInteger, "TTL with expire returns an integer");
  test::Require(ttl_response.integer == 1, "TTL floors remaining seconds");

  auto expired_get_response = Exec(dispatcher, engine, now_us + 2'000'000, {"GET", "k"});
  RequireType(expired_get_response, test::ResponseType::kNullBulkString,
              "GET expired key returns null bulk");

  auto reset_response = Exec(dispatcher, engine, now_us + 2'000'000, {"SET", "k", "v2"});
  RequireType(reset_response, test::ResponseType::kSimpleString,
              "SET after expire returns a simple string");
  test::Require(Exec(dispatcher, engine, now_us + 2'000'000, {"TTL", "k"}).integer == -1,
                "SET clears prior TTL");

  auto delete_now_response = Exec(dispatcher, engine, now_us + 2'000'000, {"EXPIRE", "k", "0"});
  RequireType(delete_now_response, test::ResponseType::kInteger, "EXPIRE <= 0 returns an integer");
  test::Require(delete_now_response.integer == 1, "EXPIRE <= 0 deletes existing key");
  RequireType(Exec(dispatcher, engine, now_us + 2'000'000, {"GET", "k"}),
              test::ResponseType::kNullBulkString, "GET immediately deleted key returns null bulk");

  auto missing_del_response = Exec(dispatcher, engine, now_us + 2'000'000, {"DEL", "k"});
  RequireType(missing_del_response, test::ResponseType::kInteger,
              "DEL missing key returns an integer");
  test::Require(missing_del_response.integer == 0, "DEL missing key returns 0");

  (void)Exec(dispatcher, engine, now_us + 2'000'000, {"SET", "k", "v3"});
  auto del_response = Exec(dispatcher, engine, now_us + 2'000'000, {"DEL", "k"});
  RequireType(del_response, test::ResponseType::kInteger, "DEL returns an integer");
  test::Require(del_response.integer == 1, "DEL removes key");

  (void)Exec(dispatcher, engine, now_us + 2'000'000, {"SET", "k1", "v"});
  (void)Exec(dispatcher, engine, now_us + 2'000'000, {"SET", "k2", "v"});
  auto multi_del_response =
      Exec(dispatcher, engine, now_us + 2'000'000, {"DEL", "k1", "missing", "k2"});
  RequireInteger(multi_del_response, 2, "DEL removes multiple keys");
}

CACHE_TEST(ExpireUsesSaturatedTtlInBinlog) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 0;

  (void)Exec(dispatcher, engine, now_us, {"SET", "overflow", "v"});

  const std::string max_int = std::to_string(std::numeric_limits<std::int64_t>::max());
  auto expire_response = Exec(dispatcher, engine, now_us, {"EXPIRE", "overflow", max_int});
  RequireType(expire_response, test::ResponseType::kInteger, "overflow EXPIRE returns an integer");
  test::Require(expire_response.integer == 1, "overflow EXPIRE succeeds for existing key");

  auto get_response = Exec(dispatcher, engine, now_us, {"GET", "overflow"});
  RequireType(get_response, test::ResponseType::kBulkString,
              "saturated EXPIRE keeps key readable before deadline");
  test::RequireEqual(get_response.text, "v", "saturated EXPIRE keeps value");

  auto logs = engine.CopySlotLogsAfter(common::SlotForKey("overflow"), 0, 10);
  test::Require(logs.size() == 2, "SET and EXPIRE logs are present");
  test::Require(logs[1].args[0] == "EXPIRE", "second log records EXPIRE");
  test::Require(logs[1].deadline_us == std::numeric_limits<std::uint64_t>::max(),
                "EXPIRE log stores saturated absolute deadline");
}

CACHE_TEST(ExpireAlwaysRequiresDuration) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  auto response = Exec(dispatcher, engine, 1000, {"EXPIRE", "ttl"});
  test::Require(response.type == test::ResponseType::kError, "EXPIRE requires its duration");
}

CACHE_TEST(HashSetAndZSetCommandsMatchRedisSubset) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 10'000;

  test::Require(Exec(dispatcher, engine, now_us, {"HSET", "h", "f", "v"}).integer == 1,
                "HSET new field returns 1");
  test::Require(Exec(dispatcher, engine, now_us, {"HSET", "h", "f", "v2"}).integer == 0,
                "HSET existing field returns 0");
  test::RequireEqual(Exec(dispatcher, engine, now_us, {"HGET", "h", "f"}).text, "v2",
                     "HGET returns updated value");

  test::Require(Exec(dispatcher, engine, now_us, {"SADD", "s", "m"}).integer == 1,
                "SADD new member returns 1");
  test::Require(Exec(dispatcher, engine, now_us, {"SADD", "s", "m"}).integer == 0,
                "SADD existing member returns 0");
  test::Require(Exec(dispatcher, engine, now_us, {"SISMEMBER", "s", "m"}).integer == 1,
                "SISMEMBER returns 1");

  test::Require(Exec(dispatcher, engine, now_us, {"ZADD", "z", "1.5", "m"}).integer == 1,
                "ZADD new member returns 1");
  test::Require(Exec(dispatcher, engine, now_us, {"ZADD", "z", "2.5", "m"}).integer == 0,
                "ZADD existing member returns 0");
  test::RequireEqual(Exec(dispatcher, engine, now_us, {"ZSCORE", "z", "m"}).text, "2.5",
                     "ZSCORE returns score");
}

CACHE_TEST(StringCommandsMatchRedis62CoreSemantics) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 1'000'000;

  RequireSimpleString(Exec(dispatcher, engine, now_us, {"SET", "s", "one", "EX", "10"}), "OK",
                      "SET accepts EX");
  RequireBulk(Exec(dispatcher, engine, now_us, {"SET", "s", "two", "GET"}), "one",
              "SET GET returns old value");
  RequireInteger(Exec(dispatcher, engine, now_us, {"TTL", "s"}), -1,
                 "SET without KEEPTTL clears TTL");

  RequireSimpleString(Exec(dispatcher, engine, now_us, {"SET", "s", "ttl", "EX", "10"}), "OK",
                      "SET resets value with TTL");
  RequireType(Exec(dispatcher, engine, now_us, {"SET", "s", "blocked", "NX", "GET"}),
              test::ResponseType::kError, "Redis 6.2 rejects SET NX GET combination");
  RequireNullBulk(Exec(dispatcher, engine, now_us, {"SET", "s", "blocked", "NX"}),
                  "SET NX returns null bulk when condition fails");
  RequireBulk(Exec(dispatcher, engine, now_us, {"GET", "s"}), "ttl",
              "SET NX does not overwrite existing key");
  RequireSimpleString(Exec(dispatcher, engine, now_us, {"SET", "s", "kept", "XX", "KEEPTTL"}), "OK",
                      "SET XX KEEPTTL updates existing key");
  test::Require(Exec(dispatcher, engine, now_us, {"TTL", "s"}).integer > 0,
                "SET KEEPTTL preserves TTL");

  const auto unix_now_seconds = now_us / 1'000'000;
  RequireSimpleString(Exec(dispatcher, engine, now_us,
                           {"SET", "abs-sec", "v", "EXAT", std::to_string(unix_now_seconds + 10)}),
                      "OK", "SET accepts EXAT");
  const auto exat_ttl = Exec(dispatcher, engine, now_us, {"TTL", "abs-sec"});
  RequireType(exat_ttl, test::ResponseType::kInteger, "SET EXAT stores a TTL");
  test::Require(exat_ttl.integer >= 5 && exat_ttl.integer <= 10,
                "SET EXAT translates unix time to relative TTL");

  const auto unix_now_milliseconds = now_us / 1000;
  RequireSimpleString(
      Exec(dispatcher, engine, now_us,
           {"SET", "abs-ms", "v", "PXAT", std::to_string(unix_now_milliseconds + 10000)}),
      "OK", "SET accepts PXAT");
  const auto pxat_ttl = Exec(dispatcher, engine, now_us, {"TTL", "abs-ms"});
  RequireType(pxat_ttl, test::ResponseType::kInteger, "SET PXAT stores a TTL");
  test::Require(pxat_ttl.integer >= 5 && pxat_ttl.integer <= 10,
                "SET PXAT translates unix time to relative TTL");

  RequireInteger(Exec(dispatcher, engine, now_us, {"SETNX", "s", "no"}), 0,
                 "SETNX existing key returns 0");
  RequireInteger(Exec(dispatcher, engine, now_us, {"SETNX", "new", "yes"}), 1,
                 "SETNX missing key returns 1");
  auto mget = Exec(dispatcher, engine, now_us, {"MGET", "s", "missing", "new"});
  RequireType(mget, test::ResponseType::kArray, "MGET returns an array");
  test::Require(mget.elements.size() == 3, "MGET returns one item per key");
  RequireBulk(mget.elements[0], "kept", "MGET returns first value");
  RequireNullBulk(mget.elements[1], "MGET missing element is null bulk");
  RequireBulk(mget.elements[2], "yes", "MGET returns last value");

  RequireBulk(Exec(dispatcher, engine, now_us, {"GETSET", "new", "old"}), "yes",
              "GETSET returns old value");
  RequireBulk(Exec(dispatcher, engine, now_us, {"GET", "new"}), "old", "GETSET stores new value");
  RequireInteger(Exec(dispatcher, engine, now_us, {"APPEND", "new", "-tail"}), 8,
                 "APPEND returns new string length");
  RequireInteger(Exec(dispatcher, engine, now_us, {"STRLEN", "new"}), 8,
                 "STRLEN returns string length");
  RequireBulk(Exec(dispatcher, engine, now_us, {"GET", "new"}), "old-tail",
              "APPEND changes string value");

  RequireInteger(Exec(dispatcher, engine, now_us, {"INCR", "counter"}), 1,
                 "INCR creates integer string");
  RequireInteger(Exec(dispatcher, engine, now_us, {"INCRBY", "counter", "9"}), 10,
                 "INCRBY adds delta");
  RequireInteger(Exec(dispatcher, engine, now_us, {"DECR", "counter"}), 9, "DECR subtracts one");
  RequireInteger(Exec(dispatcher, engine, now_us, {"DECRBY", "counter", "4"}), 5,
                 "DECRBY subtracts delta");

  RequireSimpleString(Exec(dispatcher, engine, now_us, {"SET", "bad-int", "abc"}), "OK",
                      "SET stores non-integer string");
  RequireType(Exec(dispatcher, engine, now_us, {"INCR", "bad-int"}), test::ResponseType::kError,
              "INCR rejects non-integer strings");
  RequireSimpleString(Exec(dispatcher, engine, now_us, {"SET", "bad-leading", " 11"}), "OK",
                      "SET stores leading-space integer string");
  RequireErrorContaining(Exec(dispatcher, engine, now_us, {"INCR", "bad-leading"}),
                         "not an integer", "INCR rejects leading whitespace");
  RequireSimpleString(Exec(dispatcher, engine, now_us, {"SET", "neg-zero", "-0"}), "OK",
                      "SET stores -0");
  RequireErrorContaining(Exec(dispatcher, engine, now_us, {"INCR", "neg-zero"}), "not an integer",
                         "INCR rejects -0");
  RequireSimpleString(Exec(dispatcher, engine, now_us, {"SET", "lead-zero", "007"}), "OK",
                      "SET stores leading-zero integer");
  RequireErrorContaining(Exec(dispatcher, engine, now_us, {"INCR", "lead-zero"}), "not an integer",
                         "INCR rejects leading zeros");
  RequireErrorContaining(
      Exec(dispatcher, engine, now_us, {"SET", "too-far", "v", "EX", "10000000000000000"}),
      "invalid expire time in set",
      "SET EX rejects expiration that overflows Redis expire storage");
}

CACHE_TEST(HashCommandsMatchRedis62CoreSemantics) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 2'000'000;

  RequireInteger(Exec(dispatcher, engine, now_us, {"HSET", "h", "a", "1", "b", "two"}), 2,
                 "HSET accepts multiple field-value pairs");
  RequireInteger(Exec(dispatcher, engine, now_us, {"HSET", "h", "a", "3", "c", "4"}), 1,
                 "HSET counts only newly added fields");
  RequireSimpleString(Exec(dispatcher, engine, now_us, {"HMSET", "h", "d", "5", "e", "6"}), "OK",
                      "HMSET returns OK");
  auto hmget = Exec(dispatcher, engine, now_us, {"HMGET", "h", "a", "missing", "d"});
  RequireType(hmget, test::ResponseType::kArray, "HMGET returns an array");
  test::Require(hmget.elements.size() == 3, "HMGET returns one item per field");
  RequireBulk(hmget.elements[0], "3", "HMGET returns first field");
  RequireNullBulk(hmget.elements[1], "HMGET missing field is null bulk");
  RequireBulk(hmget.elements[2], "5", "HMGET returns last field");
  RequireInteger(Exec(dispatcher, engine, now_us, {"HEXISTS", "h", "b"}), 1,
                 "HEXISTS returns 1 for existing field");
  RequireInteger(Exec(dispatcher, engine, now_us, {"HLEN", "h"}), 5, "HLEN counts fields");
  RequireInteger(Exec(dispatcher, engine, now_us, {"HSTRLEN", "h", "b"}), 3,
                 "HSTRLEN returns value length");
  RequireInteger(Exec(dispatcher, engine, now_us, {"HINCRBY", "h", "a", "7"}), 10,
                 "HINCRBY updates integer field");
  RequireBulk(Exec(dispatcher, engine, now_us, {"HGET", "h", "a"}), "10",
              "HINCRBY stores updated integer");
  (void)Exec(dispatcher, engine, now_us, {"HSET", "hincr-space", "space", " 11"});
  RequireErrorContaining(Exec(dispatcher, engine, now_us, {"HINCRBY", "hincr-space", "space", "1"}),
                         "not an integer", "HINCRBY rejects leading whitespace");
  (void)Exec(dispatcher, engine, now_us, {"HSET", "hincr-space", "neg0", "-0", "lead0", "005"});
  RequireErrorContaining(Exec(dispatcher, engine, now_us, {"HINCRBY", "hincr-space", "neg0", "1"}),
                         "not an integer", "HINCRBY rejects -0");
  RequireErrorContaining(Exec(dispatcher, engine, now_us, {"HINCRBY", "hincr-space", "lead0", "1"}),
                         "not an integer", "HINCRBY rejects leading zeros");

  auto keys = Exec(dispatcher, engine, now_us, {"HKEYS", "h"});
  test::Require(ArrayHasBulkText(keys, "a") && ArrayHasBulkText(keys, "e"),
                "HKEYS returns hash fields");
  auto values = Exec(dispatcher, engine, now_us, {"HVALS", "h"});
  test::Require(ArrayHasBulkText(values, "10") && ArrayHasBulkText(values, "6"),
                "HVALS returns hash values");
  auto all = Exec(dispatcher, engine, now_us, {"HGETALL", "h"});
  test::Require(ArrayHasBulkText(all, "a") && ArrayHasBulkText(all, "10"),
                "HGETALL returns field-value entries");

  RequireInteger(Exec(dispatcher, engine, now_us, {"HDEL", "h", "a", "missing", "b"}), 2,
                 "HDEL removes existing fields only");
  RequireInteger(Exec(dispatcher, engine, now_us, {"HLEN", "h"}), 3, "HDEL updates field count");
  RequireInteger(Exec(dispatcher, engine, now_us, {"HDEL", "single", "x"}), 0,
                 "HDEL missing key returns 0");
  RequireInteger(Exec(dispatcher, engine, now_us, {"HSET", "single", "x", "y"}), 1,
                 "HSET creates single-field hash");
  RequireInteger(Exec(dispatcher, engine, now_us, {"HDEL", "single", "x"}), 1,
                 "HDEL removes final field");
  RequireInteger(Exec(dispatcher, engine, now_us, {"SETNX", "single", "str"}), 1,
                 "removing final hash field deletes key");
}

CACHE_TEST(SetCommandsMatchRedis62CoreSemantics) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 3'000'000;

  RequireInteger(Exec(dispatcher, engine, now_us, {"SADD", "s", "a", "b", "c", "a"}), 3,
                 "SADD accepts multiple members and counts new ones");
  RequireInteger(Exec(dispatcher, engine, now_us, {"SCARD", "s"}), 3,
                 "SCARD returns set cardinality");
  RequireArrayIntegers(Exec(dispatcher, engine, now_us, {"SMISMEMBER", "s", "a", "x", "c"}),
                       {1, 0, 1}, "SMISMEMBER returns membership flags");
  auto members = Exec(dispatcher, engine, now_us, {"SMEMBERS", "s"});
  test::Require(ArrayHasBulkText(members, "a") && ArrayHasBulkText(members, "c"),
                "SMEMBERS returns set members");
  RequireInteger(Exec(dispatcher, engine, now_us, {"SREM", "s", "b", "x"}), 1,
                 "SREM removes existing members only");
  RequireInteger(Exec(dispatcher, engine, now_us, {"SCARD", "s"}), 2, "SREM updates cardinality");

  auto random_one = Exec(dispatcher, engine, now_us, {"SRANDMEMBER", "s"});
  RequireType(random_one, test::ResponseType::kBulkString,
              "SRANDMEMBER without count returns one bulk string");
  auto random_many = Exec(dispatcher, engine, now_us, {"SRANDMEMBER", "s", "3"});
  RequireType(random_many, test::ResponseType::kArray, "SRANDMEMBER with count returns array");
  test::Require(random_many.elements.size() <= 2,
                "positive SRANDMEMBER count does not exceed cardinality");
  RequireErrorContaining(
      Exec(dispatcher, engine, now_us, {"SRANDMEMBER", "s", "-9223372036854775808"}),
      "value is out of range", "SRANDMEMBER rejects minimum int64 count as out of range");
  auto popped = Exec(dispatcher, engine, now_us, {"SPOP", "s", "2"});
  RequireType(popped, test::ResponseType::kArray, "SPOP with count returns array");
  test::Require(popped.elements.size() == 2, "SPOP removes requested members");
  RequireInteger(Exec(dispatcher, engine, now_us, {"SCARD", "s"}), 0,
                 "SPOP removes popped members");
  RequireInteger(Exec(dispatcher, engine, now_us, {"SETNX", "s", "str"}), 1,
                 "removing final set member deletes key");
}

CACHE_TEST(ZSetCommandsMatchRedis62CoreSemantics) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 4'000'000;

  RequireInteger(
      Exec(dispatcher, engine, now_us, {"ZADD", "z", "1", "one", "2", "two", "3", "three"}), 3,
      "ZADD accepts multiple score-member pairs");
  const std::initializer_list<std::string_view> nx_batch{"ZADD", "z",    "NX", "CH",  "10", "one",
                                                         "4",    "four", "99", "two", "40", "four"};
  RequireInteger(Exec(dispatcher, engine, now_us, nx_batch), 1,
                 "ZADD NX CH counts a repeated new member once");
  const auto nx_seq = engine.SlotPublishedSeq(common::SlotForKey("z"));
  RequireInteger(Exec(dispatcher, engine, now_us, nx_batch), 0,
                 "retrying ZADD NX CH skips all existing members");
  test::Require(engine.SlotPublishedSeq(common::SlotForKey("z")) == nx_seq,
                "retrying ZADD NX CH does not publish another log");
  RequireBulk(Exec(dispatcher, engine, now_us, {"ZSCORE", "z", "one"}), "1",
              "ZADD NX does not update existing member");
  RequireInteger(
      Exec(dispatcher, engine, now_us, {"ZADD", "z", "XX", "CH", "5", "two", "6", "missing"}), 1,
      "ZADD XX CH counts changed existing members");
  RequireBulk(Exec(dispatcher, engine, now_us, {"ZSCORE", "z", "two"}), "5",
              "ZADD XX updates existing member");
  RequireInteger(Exec(dispatcher, engine, now_us, {"ZADD", "z", "GT", "CH", "4", "one"}), 1,
                 "ZADD GT updates only greater scores");
  RequireInteger(Exec(dispatcher, engine, now_us, {"ZADD", "z", "LT", "CH", "3", "one"}), 1,
                 "ZADD LT updates only lower scores");
  RequireBulk(Exec(dispatcher, engine, now_us, {"ZADD", "z", "INCR", "2", "one"}), "5",
              "ZADD INCR returns incremented score");
  RequireBulk(Exec(dispatcher, engine, now_us, {"ZINCRBY", "z", "1.5", "one"}), "6.5",
              "ZINCRBY increments score");
  RequireInteger(Exec(dispatcher, engine, now_us, {"ZCARD", "z"}), 4, "ZCARD returns cardinality");
  RequireInteger(Exec(dispatcher, engine, now_us, {"ZRANK", "z", "three"}), 0,
                 "ZRANK returns zero-based rank");
  RequireInteger(Exec(dispatcher, engine, now_us, {"ZREVRANK", "z", "one"}), 0,
                 "ZREVRANK returns reverse rank");
  RequireInteger(Exec(dispatcher, engine, now_us, {"ZCOUNT", "z", "(3", "+inf"}), 3,
                 "ZCOUNT supports exclusive and infinity bounds");

  RequireArrayTexts(Exec(dispatcher, engine, now_us, {"ZRANGE", "z", "0", "-1", "WITHSCORES"}),
                    {"three", "3", "four", "4", "two", "5", "one", "6.5"},
                    "ZRANGE rank WITHSCORES returns ordered members and scores");
  RequireArrayTexts(Exec(dispatcher, engine, now_us,
                         {"ZRANGE", "z", "+inf", "(4", "BYSCORE", "REV", "LIMIT", "0", "2"}),
                    {"one", "two"}, "ZRANGE BYSCORE REV LIMIT works");
  RequireArrayTexts(Exec(dispatcher, engine, now_us, {"ZRANGE", "z", "[o", "+", "BYLEX"}),
                    {"one", "three", "two"}, "ZRANGE BYLEX filters lexicographic members");

  RequireInteger(Exec(dispatcher, engine, now_us, {"ZREM", "z", "one", "none"}), 1,
                 "ZREM removes existing members only");
  RequireInteger(Exec(dispatcher, engine, now_us, {"ZCARD", "z"}), 3, "ZREM updates cardinality");
  RequireInteger(Exec(dispatcher, engine, now_us, {"ZADD", "single-z", "1", "m"}), 1,
                 "ZADD creates single-member sorted set");
  RequireInteger(Exec(dispatcher, engine, now_us, {"ZREM", "single-z", "m"}), 1,
                 "ZREM removes final member");
  RequireInteger(Exec(dispatcher, engine, now_us, {"SETNX", "single-z", "str"}), 1,
                 "removing final zset member deletes key");

  RequireInteger(
      Exec(dispatcher, engine, now_us,
           {"ZADD", "z-inf", "-inf", "lo", "+inf", "hi", "1e-320", "sub", "1e308", "big"}),
      4, "ZADD accepts +/-inf and subnormal scores");
  RequireBulk(Exec(dispatcher, engine, now_us, {"ZSCORE", "z-inf", "lo"}), "-inf",
              "ZSCORE formats -inf");
  RequireBulk(Exec(dispatcher, engine, now_us, {"ZSCORE", "z-inf", "hi"}), "inf",
              "ZSCORE formats +inf");
  RequireBulk(Exec(dispatcher, engine, now_us, {"ZINCRBY", "z-inf", "1e308", "big"}), "inf",
              "ZINCRBY overflow produces +inf");
  RequireType(Exec(dispatcher, engine, now_us, {"ZINCRBY", "z-inf", "-inf", "hi"}),
              test::ResponseType::kError, "ZINCRBY +inf + -inf rejects NaN");
  RequireArrayTexts(
      Exec(dispatcher, engine, now_us, {"ZRANGE", "z-inf", "(-inf", "(+inf", "BYSCORE"}), {"sub"},
      "ZRANGE exclusive inf bounds exclude +/-inf members");
}

CACHE_TEST(CommandDispatcherParsesAndExecutesRespArgs) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 1000;

  auto set = Exec(dispatcher, engine, now_us, {"set", "a", "1"});
  test::RequireEqual(set.text, "OK", "dispatcher executes SET");

  auto get = Exec(dispatcher, engine, now_us, {"GET", "a"});
  test::RequireEqual(get.text, "1", "dispatcher executes GET");

  std::vector<std::string_view> get_views = {"GET", "a"};
  auto get_view = test::Exec(dispatcher, engine, now_us, get_views);
  test::RequireEqual(get_view.text, "1", "string_view overload executes GET");

  auto hset = Exec(dispatcher, engine, now_us, {"HSET", "h", "f", "v"});
  test::Require(hset.integer == 1, "dispatcher executes HSET");
  auto hget = Exec(dispatcher, engine, now_us, {"hget", "h", "f"});
  test::RequireEqual(hget.text, "v", "dispatcher executes HGET");

  auto sadd = Exec(dispatcher, engine, now_us, {"SADD", "s", "m"});
  test::Require(sadd.integer == 1, "dispatcher executes SADD");
  auto sismember = Exec(dispatcher, engine, now_us, {"SISMEMBER", "s", "m"});
  test::Require(sismember.integer == 1, "dispatcher executes SISMEMBER");

  auto zadd = Exec(dispatcher, engine, now_us, {"ZADD", "z", "1.5", "m"});
  test::Require(zadd.integer == 1, "dispatcher executes ZADD");
  auto zscore = Exec(dispatcher, engine, now_us, {"ZSCORE", "z", "m"});
  test::RequireEqual(zscore.text, "1.5", "dispatcher executes ZSCORE");

  auto expire = Exec(dispatcher, engine, now_us, {"EXPIRE", "a", "2"});
  test::Require(expire.integer == 1, "dispatcher parses EXPIRE integer");
  auto ttl = Exec(dispatcher, engine, now_us, {"TTL", "a"});
  test::Require(ttl.integer == 2, "dispatcher executes TTL");
  auto del = Exec(dispatcher, engine, now_us, {"DEL", "a"});
  test::Require(del.integer == 1, "dispatcher executes DEL");

  auto wrong_arity = Exec(dispatcher, engine, now_us, {"GET"});
  test::Require(wrong_arity.type == test::ResponseType::kError, "wrong arity returns error");

  auto invalid_score = Exec(dispatcher, engine, now_us, {"ZADD", "z", "nan", "m"});
  test::Require(invalid_score.type == test::ResponseType::kError, "invalid score returns error");

  auto invalid_integer = Exec(dispatcher, engine, now_us, {"EXPIRE", "a", "oops"});
  test::Require(invalid_integer.type == test::ResponseType::kError,
                "invalid integer returns error");

  auto unknown = Exec(dispatcher, engine, now_us, {"NOPE", "a"});
  test::Require(unknown.type == test::ResponseType::kError, "unknown command returns error");
}

CACHE_TEST(CommandDispatcherClassifiesWriteCommands) {
  command::CommandDispatcher dispatcher;

  test::Require(dispatcher.IsWriteCommand("SET"), "SET is write command");
  test::Require(dispatcher.IsWriteCommand("set"), "command classification is case-insensitive");
  test::Require(dispatcher.IsWriteCommand("HSET"), "HSET is write command");
  test::Require(dispatcher.IsWriteCommand("SADD"), "SADD is write command");
  test::Require(dispatcher.IsWriteCommand("ZADD"), "ZADD is write command");
  test::Require(dispatcher.IsWriteCommand("DEL"), "DEL is write command");
  test::Require(dispatcher.IsWriteCommand("EXPIRE"), "EXPIRE is write command");
  for (std::string_view cmd : {"SETNX", "GETSET", "APPEND", "INCR", "DECR", "INCRBY", "DECRBY",
                               "HDEL", "HMSET", "HINCRBY", "SREM", "SPOP", "ZREM", "ZINCRBY"}) {
    test::Require(dispatcher.IsWriteCommand(cmd), "new write command is classified");
  }

  test::Require(!dispatcher.IsWriteCommand("GET"), "GET is read command");
  test::Require(!dispatcher.IsWriteCommand("MGET"), "MGET is read command");
  test::Require(!dispatcher.IsWriteCommand("STRLEN"), "STRLEN is read command");
  test::Require(!dispatcher.IsWriteCommand("HGET"), "HGET is read command");
  test::Require(!dispatcher.IsWriteCommand("HMGET"), "HMGET is read command");
  test::Require(!dispatcher.IsWriteCommand("HKEYS"), "HKEYS is read command");
  test::Require(!dispatcher.IsWriteCommand("SISMEMBER"), "SISMEMBER is read command");
  test::Require(!dispatcher.IsWriteCommand("SMEMBERS"), "SMEMBERS is read command");
  test::Require(!dispatcher.IsWriteCommand("SRANDMEMBER"), "SRANDMEMBER is read command");
  test::Require(!dispatcher.IsWriteCommand("ZSCORE"), "ZSCORE is read command");
  test::Require(!dispatcher.IsWriteCommand("ZRANGE"), "ZRANGE is read command");
  test::Require(!dispatcher.IsWriteCommand("TTL"), "TTL is read command");
  test::Require(!dispatcher.IsWriteCommand("NO_SUCH_COMMAND"),
                "unknown command is not classified as write");
}

CACHE_TEST(NewWriteCommandsStoreReplayableArgv) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 5'000'000;

  (void)Exec(dispatcher, engine, now_us, {"SET", "str-log", "a"});
  (void)Exec(dispatcher, engine, now_us, {"APPEND", "str-log", "b"});
  test::Require(SlotHasLogCommand(engine, "str-log", "APPEND"), "APPEND stores replayable argv");

  (void)Exec(dispatcher, engine, now_us, {"HSET", "hash-log", "f", "v"});
  (void)Exec(dispatcher, engine, now_us, {"HDEL", "hash-log", "f"});
  test::Require(SlotHasLogCommand(engine, "hash-log", "HDEL"), "HDEL stores replayable argv");

  (void)Exec(dispatcher, engine, now_us, {"SADD", "set-log", "m"});
  (void)Exec(dispatcher, engine, now_us, {"SREM", "set-log", "m"});
  test::Require(SlotHasLogCommand(engine, "set-log", "SREM"), "SREM stores replayable argv");

  (void)Exec(dispatcher, engine, now_us, {"ZADD", "z-log", "1", "m"});
  (void)Exec(dispatcher, engine, now_us, {"ZINCRBY", "z-log", "2", "m"});
  (void)Exec(dispatcher, engine, now_us, {"ZREM", "z-log", "m"});
  test::Require(SlotHasLogCommand(engine, "z-log", "ZINCRBY"), "ZINCRBY stores replayable argv");
  test::Require(SlotHasLogCommand(engine, "z-log", "ZREM"), "ZREM stores replayable argv");
}

CACHE_TEST(UnsupportedRedis62CommandsRemainUnregistered) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  const std::uint64_t now_us = 6'000'000;

  for (std::string_view cmd :
       {"MSET",           "MSETNX",         "SETEX",        "PSETEX",          "GETDEL",
        "GETEX",          "GETRANGE",       "SETRANGE",     "GETBIT",          "SETBIT",
        "BITCOUNT",       "BITFIELD",       "BITFIELD_RO",  "BITOP",           "BITPOS",
        "INCRBYFLOAT",    "HSETNX",         "HINCRBYFLOAT", "HRANDFIELD",      "HSCAN",
        "SINTER",         "SUNION",         "SDIFF",        "SINTERCARD",      "SINTERSTORE",
        "SUNIONSTORE",    "SDIFFSTORE",     "SMOVE",        "SSCAN",           "ZMSCORE",
        "ZRANDMEMBER",    "ZPOPMIN",        "ZPOPMAX",      "BZPOPMIN",        "BZPOPMAX",
        "ZUNION",         "ZINTER",         "ZDIFF",        "ZRANGEBYSCORE",   "ZREVRANGEBYSCORE",
        "ZRANGEBYLEX",    "ZREVRANGEBYLEX", "ZREVRANGE",    "ZREMRANGEBYRANK", "ZREMRANGEBYSCORE",
        "ZREMRANGEBYLEX", "ZLEXCOUNT",      "ZRANGESTORE",  "ZUNIONSTORE",     "ZINTERSTORE",
        "ZDIFFSTORE",     "ZSCAN"}) {
    auto response = Exec(dispatcher, engine, now_us, {cmd, "k"});
    RequireType(response, test::ResponseType::kError, "unsupported command returns error");
    test::Require(response.text.find("ERR unknown command") == 0,
                  "unsupported command remains unregistered");
  }
}

CACHE_TEST(CollectionCommandsPreserveDuplicatesAndByteOrderAcrossPromotion) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  auto run = [&](std::initializer_list<std::string_view> args) {
    return Exec(dispatcher, engine, 1'000'000, args);
  };
  const std::string_view binary("\xff\0", 2);
  const std::string large(5000, 'a');
  std::string request_value = large;
  RequireInteger(run({"HSET", "h", "2", "first", binary, "", "2", "last"}), 2,
                 "new fields count once in a batch");
  RequireBulk(run({"HGET", "h", binary}), "", "empty field value is present");
  RequireInteger(run({"HSET", "h", "2", request_value, "10", "a", "10", "b"}), 1,
                 "promotion counts an overwritten field and a new field correctly");
  request_value.front() = 'x';
  auto require_unordered = [](const test::Response& response,
                              std::vector<std::string_view> expected, const char* label) {
    test::Require(
        response.type == test::ResponseType::kArray && response.elements.size() == expected.size(),
        label);
    std::vector<std::string_view> actual;
    actual.reserve(response.elements.size());
    for (const auto& elem : response.elements) {
      test::Require(elem.type == test::ResponseType::kBulkString, label);
      actual.push_back(elem.text);
    }
    std::sort(actual.begin(), actual.end());
    std::sort(expected.begin(), expected.end());
    test::Require(actual == expected, label);
  };
  require_unordered(run({"HKEYS", "h"}), {"10", "2", binary}, "promoted hash fields");
  RequireArrayTexts(run({"HMGET", "h", "2", "10"}), {large, "b"}, "last field values");
  const auto hseq = engine.SlotPublishedSeq(common::SlotForKey("h"));
  RequireInteger(run({"HSET", "h", "2", large, "10", "b"}), 0, "identical fields add nothing");
  test::Require(engine.SlotPublishedSeq(common::SlotForKey("h")) == hseq + 1,
                "identical HSET still publishes its log");
  RequireInteger(run({"HDEL", "h", "2", "10", binary, binary}), 3, "remove all fields once");
  RequireInteger(run({"EXISTS", "h"}), 0, "deleting the last field removes the hash");

  RequireInteger(run({"SADD", "s", "2", binary, "2"}), 2, "compact set deduplicates");
  request_value = large;
  RequireInteger(run({"SADD", "s", request_value, binary, "10", request_value}), 2,
                 "promoting set deduplicates");
  request_value.front() = 'x';
  const auto seq = engine.SlotPublishedSeq(common::SlotForKey("s"));
  RequireInteger(run({"SADD", "s", large, "10", large}), 0, "duplicate batch is a no-op");
  test::Require(engine.SlotPublishedSeq(common::SlotForKey("s")) == seq,
                "no log for duplicate batch");
  require_unordered(run({"SMEMBERS", "s"}), {"10", "2", large, binary}, "promoted set members");
  RequireInteger(run({"SREM", "s", large, "10", "2", binary, binary}), 4,
                 "remove all members once");
  RequireInteger(run({"EXISTS", "s"}), 0, "deleting the last member removes the set");

  RequireInteger(run({"ZADD", "z", "NX", "1", binary, "2", "other", "9", binary}), 2,
                 "NX keeps the first score for a repeated new member");
  const auto zseq = engine.SlotPublishedSeq(common::SlotForKey("z"));
  RequireInteger(run({"ZADD", "z", "CH", "3", binary, "2", "other", "1", binary}), 2,
                 "CH counts both accepted changes even when the score returns to its old value");
  test::Require(engine.SlotPublishedSeq(common::SlotForKey("z")) == zseq + 1,
                "restoring the original score in one command still publishes a log");
  RequireInteger(run({"ZADD", "z", "GT", "CH", "4", binary, "1", large, "3", binary}), 2,
                 "GT sees the preceding score for a repeated member during promotion");
  RequireBulk(run({"ZSCORE", "z", binary}), "4", "rejected trailing score leaves the prior update");
  RequireInteger(run({"ZADD", "z", "XX", "LT", "5", binary, "1", "missing"}), 0,
                 "all updates can be rejected on an existing tree");
  test::Require(engine.SlotPublishedSeq(common::SlotForKey("z")) == zseq + 2,
                "fully rejected batch does not advance the slot");
  // ZRANGE BYLEX must stay lexicographically ordered even after Hash-Trie promotion.
  RequireInteger(run({"ZADD", "z-lex", "0", large, "0", "b", "0", "a", "0", binary}), 4,
                 "promoted equal-score zset inserted");
  RequireArrayTexts(run({"ZRANGE", "z-lex", "-", "+", "BYLEX"}), {"a", large, "b", binary},
                    "promoted ZRANGE BYLEX sorts members lexicographically");
  RequireArrayTexts(run({"ZRANGE", "z-lex", "+", "-", "BYLEX", "REV", "LIMIT", "1", "2"}),
                    {"b", large}, "promoted ZRANGE BYLEX REV LIMIT respects order");

  // Single-item long-string writes borrow request views and copy into owned storage.
  std::string long_field(32, 'f');
  std::string long_val(64, 'v');
  RequireInteger(run({"HSET", "h-view", long_field, long_val}), 1,
                 "single-item HSET inserts long field and value");
  long_val.front() = 'X';
  RequireBulk(run({"HGET", "h-view", long_field}), std::string(64, 'v'),
              "single-item HSET owns its stored value");
  RequireInteger(run({"HINCRBY", "h-view", "long-counter-field-name-1234", "7"}), 7,
                 "HINCRBY creates long field via view");
  RequireBulk(run({"HGET", "h-view", "long-counter-field-name-1234"}), "7",
              "HINCRBY stores updated counter");

  std::string long_member(32, 'm');
  RequireInteger(run({"SADD", "s-view", long_member}), 1, "single-item SADD inserts long member");
  long_member.front() = 'Y';
  RequireInteger(run({"SISMEMBER", "s-view", std::string(32, 'm')}), 1,
                 "single-item SADD owns its stored member");
  RequireInteger(run({"SADD", "s-view", std::string(32, 'm')}), 0,
                 "single-item duplicate SADD is a no-op");

  // Empty-key unsorted ZADD NX skips existing filter and deduplicates keeping first score.
  RequireInteger(run({"ZADD", "z-nx", "NX", "9", "z-member-long-12345", "1", "a-member-long-12345",
                      "5", "z-member-long-12345"}),
                 2, "unsorted NX on empty key deduplicates repeated members");
  RequireBulk(run({"ZSCORE", "z-nx", "z-member-long-12345"}), "9",
              "unsorted NX on empty key keeps the first score");
  // Multi-input ZADD where only one member actually updates takes single-update path.
  RequireInteger(
      run({"ZADD", "z-nx", "NX", "99", "a-member-long-12345", "3", "m-member-long-12345"}), 1,
      "multi-input NX with one effective update adds only the missing member");
  RequireBulk(run({"ZSCORE", "z-nx", "m-member-long-12345"}), "3",
              "single effective update from multi-input batch is persisted");
  RequireBulk(run({"ZINCRBY", "z-nx", "2.5", "m-member-long-12345"}), "5.5",
              "ZINCRBY updates long member via view");
}

CACHE_TEST(ZSetScientificNotationScoresDoNotTruncateExponentZero) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  auto run = [&](std::initializer_list<std::string_view> args) {
    return test::Exec(dispatcher, engine, 1000, args);
  };
  RequireInteger(run({"ZADD", "zs", "1.5e20", "big", "1.5e-10", "small"}), 2,
                 "ZADD scientific scores");
  auto big = run({"ZSCORE", "zs", "big"});
  test::Require(big.type == test::ResponseType::kBulkString && std::stod(big.text) == 1.5e20,
                "ZSCORE preserves 1.5e20");
  auto small = run({"ZSCORE", "zs", "small"});
  test::Require(small.type == test::ResponseType::kBulkString && std::stod(small.text) == 1.5e-10,
                "ZSCORE preserves 1.5e-10");
}

CACHE_TEST(SRandMemberRejectsHugeNegativeCountWithoutCrashing) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  auto run = [&](std::initializer_list<std::string_view> args) {
    return test::Exec(dispatcher, engine, 1000, args);
  };
  RequireInteger(run({"SADD", "s", "a", "b"}), 2, "seed set");
  auto res = run({"SRANDMEMBER", "s", "-9223372036854775807"});
  test::Require(res.type == test::ResponseType::kError,
                "huge negative SRANDMEMBER returns error instead of throwing");
}

CACHE_TEST(SPopEmptyingSetLogsDelInsteadOfSrem) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  auto run = [&](std::initializer_list<std::string_view> args) {
    return test::Exec(dispatcher, engine, 1000, args);
  };
  RequireInteger(run({"SADD", "s", "a", "b", "c"}), 3, "seed set");
  auto res = run({"SPOP", "s", "5"});
  test::Require(res.type == test::ResponseType::kArray && res.elements.size() == 3,
                "SPOP pops all members");
  auto logs = engine.CopySlotLogsAfter(common::SlotForKey("s"), 1, 10);
  test::Require(logs.size() == 1 && logs[0].args == std::vector<std::string>{"DEL", "s"},
                "SPOP emptying set logs compact DEL instead of listing all members");
}

CACHE_TEST(ZRangeByLexRejectsWithScores) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  auto run = [&](std::initializer_list<std::string_view> args) {
    return test::Exec(dispatcher, engine, 1000, args);
  };
  RequireInteger(run({"ZADD", "z", "0", "a", "0", "b"}), 2, "seed zset");
  auto res = run({"ZRANGE", "z", "-", "+", "BYLEX", "WITHSCORES"});
  test::Require(res.type == test::ResponseType::kError,
                "ZRANGE BYLEX WITHSCORES returns syntax error");
}

CACHE_TEST(DirectWireEncodingMatchesResp2AcrossHotCommands) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  constexpr std::uint64_t t0 = 2'000'000;

  auto exec_wire = [&](std::initializer_list<std::string_view> raw, std::uint64_t now_us = 0) {
    const std::vector<std::string_view> args(raw);
    std::string wire;
    dispatcher.Execute(args, engine, now_us == 0 ? t0 : now_us, &wire);
    test::Require(!wire.empty(), std::string("non-empty RESP wire for ") + std::string(args[0]));
    (void)test::DecodeResp(wire);
    return wire;
  };

  test::RequireEqual(exec_wire({"SET", "k1", "value-longer-than-14-bytes"}), "+OK\r\n",
                     "SET wire reply");
  test::RequireEqual(exec_wire({"SET", "k2", "10", "EX", "5"}), "+OK\r\n", "SET EX wire reply");
  test::RequireEqual(exec_wire({"GET", "k1"}), "$26\r\nvalue-longer-than-14-bytes\r\n",
                     "GET hit wire reply");
  test::RequireEqual(exec_wire({"GET", "missing"}), "$-1\r\n", "GET miss wire reply");
  test::RequireEqual(exec_wire({"INCR", "k2"}), ":11\r\n", "INCR wire reply");
  test::RequireEqual(exec_wire({"INCRBY", "k2", "7"}), ":18\r\n", "INCRBY wire reply");
  test::RequireEqual(exec_wire({"DECR", "k2"}), ":17\r\n", "DECR wire reply");
  test::RequireEqual(exec_wire({"DECRBY", "k2", "3"}), ":14\r\n", "DECRBY wire reply");
  test::RequireEqual(exec_wire({"HSET", "h1", "f1", "v1-long-payload-bytes", "f2", "42"}), ":2\r\n",
                     "HSET wire reply");
  test::RequireEqual(exec_wire({"HGET", "h1", "f1"}), "$21\r\nv1-long-payload-bytes\r\n",
                     "HGET hit wire reply");
  test::RequireEqual(exec_wire({"HGET", "h1", "missing"}), "$-1\r\n", "HGET miss wire reply");
  test::Require(exec_wire({"HGET", "k1", "f1"}).rfind("-WRONGTYPE", 0) == 0,
                "HGET wrongtype wire reply");
  test::RequireEqual(exec_wire({"HMGET", "h1", "f1", "missing", "f2"}),
                     "*3\r\n$21\r\nv1-long-payload-bytes\r\n$-1\r\n$2\r\n42\r\n",
                     "HMGET wire reply");
  test::RequireEqual(exec_wire({"HLEN", "h1"}), ":2\r\n", "HLEN wire reply");
  test::RequireEqual(exec_wire({"HEXISTS", "h1", "f1"}), ":1\r\n", "HEXISTS wire reply");
  test::RequireEqual(exec_wire({"HSTRLEN", "h1", "f1"}), ":21\r\n", "HSTRLEN wire reply");
  test::RequireEqual(exec_wire({"HINCRBY", "h1", "f2", "8"}), ":50\r\n", "HINCRBY wire reply");
  const auto hgetall = test::DecodeResp(exec_wire({"HGETALL", "h1"}));
  test::Require(hgetall.type == test::ResponseType::kArray && hgetall.elements.size() == 4,
                "HGETALL wire decodes 4 entries");
  test::RequireEqual(exec_wire({"MGET", "k1", "missing", "h1", "k2"}),
                     "*4\r\n$26\r\nvalue-longer-than-14-bytes\r\n$-1\r\n$-1\r\n$2\r\n14\r\n",
                     "MGET wire reply");
  test::RequireEqual(exec_wire({"MGET", "k1", "k2"}, t0 + 6'000'000),
                     "*2\r\n$26\r\nvalue-longer-than-14-bytes\r\n$-1\r\n",
                     "MGET expired wire reply");
  test::RequireEqual(exec_wire({"EXISTS", "k1", "missing", "h1", "k2"}), ":3\r\n",
                     "EXISTS wire reply");
  test::RequireEqual(exec_wire({"SADD", "s1", "a", "b", "c"}), ":3\r\n", "SADD wire reply");
  test::RequireEqual(exec_wire({"SISMEMBER", "s1", "b"}), ":1\r\n", "SISMEMBER wire reply");
  test::RequireEqual(exec_wire({"SCARD", "s1"}), ":3\r\n", "SCARD wire reply");
  for (int i = 0; i < 100; ++i) {
    const std::string score = std::to_string(100.0 + (i % 25) * 0.5);
    const std::string member = "m:" + std::to_string(i);
    test::RequireEqual(exec_wire({"ZADD", "z1", score, member}), ":1\r\n", "ZADD seed wire reply");
  }
  test::RequireEqual(exec_wire({"ZADD", "z1", "100.5", "m:1"}), ":0\r\n", "ZADD update wire reply");
  test::RequireEqual(exec_wire({"ZSCORE", "z1", "m:1"}), "$5\r\n100.5\r\n",
                     "ZSCORE hit wire reply");
  test::RequireEqual(exec_wire({"ZSCORE", "z1", "missing"}), "$-1\r\n", "ZSCORE miss wire reply");
  test::Require(exec_wire({"ZSCORE", "k1", "m:1"}).rfind("-WRONGTYPE", 0) == 0,
                "ZSCORE wrongtype wire reply");
  test::RequireEqual(exec_wire({"ZCARD", "z1"}), ":100\r\n", "ZCARD wire reply");
  test::RequireEqual(exec_wire({"ZINCRBY", "z1", "2.25", "m:1"}), "$6\r\n102.75\r\n",
                     "ZINCRBY wire reply");
  test::Require(
      test::DecodeResp(exec_wire({"ZRANGE", "z1", "0", "9", "WITHSCORES"})).elements.size() == 20,
      "ZRANGE rank WITHSCORES wire decodes 20 entries");
  test::Require(test::DecodeResp(exec_wire({"ZRANGE", "z1", "0", "9", "REV", "WITHSCORES"}))
                        .elements.size() == 20,
                "ZRANGE REV WITHSCORES wire decodes 20 entries");
  test::Require(
      test::DecodeResp(exec_wire({"ZRANGE", "z1", "5", "70", "WITHSCORES"})).elements.size() == 132,
      "ZRANGE wide slice WITHSCORES wire decodes 132 entries");
  test::Require(test::DecodeResp(exec_wire({"ZRANGE", "z1", "101", "105", "BYSCORE", "LIMIT", "1",
                                            "5", "WITHSCORES"}))
                        .elements.size() == 10,
                "ZRANGE BYSCORE LIMIT WITHSCORES wire decodes 10 entries");
  test::Require(test::DecodeResp(exec_wire({"ZRANGE", "z1", "105", "101", "BYSCORE", "REV", "LIMIT",
                                            "0", "5", "WITHSCORES"}))
                        .elements.size() == 10,
                "ZRANGE BYSCORE REV LIMIT WITHSCORES wire decodes 10 entries");
  test::Require(
      test::DecodeResp(exec_wire({"ZRANGE", "z1", "[m:1", "[m:3", "BYLEX", "LIMIT", "0", "5"}))
              .type == test::ResponseType::kArray,
      "ZRANGE BYLEX wire decodes array");
  test::RequireEqual(exec_wire({"DEL", "k1", "missing"}), ":1\r\n", "DEL wire reply");
}

CACHE_TEST(IndexedZSetMaintainsScoreBTreeParityAcrossChurnAndSnapshot) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  constexpr std::uint64_t t0 = 5'000'000;

  auto run = [&](const std::vector<std::string>& owned) {
    return test::Exec(dispatcher, engine, t0, owned);
  };

  std::map<std::string, double> oracle;
  auto sorted_oracle = [&](bool rev) {
    std::vector<std::pair<double, std::string>> items;
    items.reserve(oracle.size());
    for (const auto& [m, s] : oracle) items.emplace_back(s, m);
    if (!rev) {
      std::sort(items.begin(), items.end());
    } else {
      std::sort(items.begin(), items.end(), std::greater<>());
    }
    return items;
  };

  // Seed 1200 entries with score ties (plus empty-string member) to cross kIndexThreshold (128).
  oracle[""] = -100.0;
  RequireInteger(run({"ZADD", "book", "-100", ""}), 1, "seed empty member");
  for (int i = 0; i < 1200; ++i) {
    const double score = static_cast<double>((i * 37) % 101) - 50.0;
    const std::string member = "ord:" + std::to_string(i);
    oracle[member] = score;
    RequireInteger(run({"ZADD", "book", std::to_string(score), member}), 1, "seed book");
  }
  // Verify ScoreBTree index is active.
  bool has_index = false;
  engine.VisitCollection("book", t0, &cache::RedisObject::ZSet,
                         [&](const cache::ZSetValue* z, bool wt) {
                           test::Require(!wt && z != nullptr, "book exists");
                           has_index = z->HasScoreIndex();
                         });
  test::Require(has_index, "1200-entry ZSet builds ScoreBTree index");

  // Mutate 200 scores (single updates, ZINCRBY, and multi-member batch).
  for (int i = 0; i < 150; ++i) {
    const std::string member = "ord:" + std::to_string(i * 7 % 1200);
    const double next = static_cast<double>((i * 19) % 120) - 60.0;
    oracle[member] = next;
    run({"ZADD", "book", std::to_string(next), member});
  }
  oracle["ord:10"] += 12.5;
  run({"ZINCRBY", "book", "12.5", "ord:10"});
  {
    std::vector<std::string> batch = {"ZADD", "book"};
    for (int i = 0; i < 20; ++i) {
      const std::string member = "ord:" + std::to_string(i * 3);
      const double next = -75.0 + i * 2.0;
      oracle[member] = next;
      batch.push_back(std::to_string(next));
      batch.push_back(member);
    }
    run(batch);
  }

  auto require_vec = [](const test::Response& response,
                        const std::vector<std::string_view>& expected, std::string_view label) {
    RequireType(response, test::ResponseType::kArray, label);
    test::Require(response.elements.size() == expected.size(), label);
    for (std::size_t i = 0; i < expected.size(); ++i) {
      RequireBulk(response.elements[i], expected[i], label);
    }
  };

  auto verify_queries = [&](std::string_view label) {
    const auto fwd = sorted_oracle(false);
    const auto rev = sorted_oracle(true);
    // Rank range <= 64 (stack path) and > 64 (heap path), forward & reverse.
    for (bool is_rev : {false, true}) {
      const auto& ref = is_rev ? rev : fwd;
      for (const auto& [lo, hi] :
           std::initializer_list<std::pair<int, int>>{{0, 9}, {10, 25}, {5, 85}}) {
        std::vector<std::string> cmd = {"ZRANGE", "book", std::to_string(lo), std::to_string(hi)};
        if (is_rev) cmd.push_back("REV");
        const auto resp = run(cmd);
        std::vector<std::string_view> expected;
        for (int i = lo; i <= hi && static_cast<std::size_t>(i) < ref.size(); ++i) {
          expected.push_back(ref[static_cast<std::size_t>(i)].second);
        }
        require_vec(resp, expected, label);
      }
    }
    // ZRANK / ZREVRANK on boundary & interior members.
    for (std::size_t pos : {std::size_t{0}, fwd.size() / 2, fwd.size() - 1}) {
      RequireInteger(run({"ZRANK", "book", fwd[pos].second}), static_cast<std::int64_t>(pos),
                     label);
      RequireInteger(run({"ZREVRANK", "book", fwd[pos].second}),
                     static_cast<std::int64_t>(fwd.size() - 1 - pos), label);
    }
    // ZCOUNT and ZRANGE BYSCORE (inclusive, exclusive, REV, LIMIT, negative count, inverted).
    std::int64_t expected_cnt = 0;
    std::vector<std::string_view> expected_excl;
    for (const auto& [s, m] : fwd) {
      if (s > -10.0 && s <= 10.0) {
        ++expected_cnt;
        expected_excl.push_back(m);
      }
    }
    RequireInteger(run({"ZCOUNT", "book", "(-10", "10"}), expected_cnt, label);
    RequireInteger(run({"ZCOUNT", "book", "10", "-10"}), 0, "inverted ZCOUNT is 0");
    RequireInteger(run({"ZCOUNT", "book", "(5", "5"}), 0, "exclusive equal ZCOUNT is 0");
    require_vec(run({"ZRANGE", "book", "(-10", "10", "BYSCORE"}), expected_excl, label);
    if (expected_excl.size() > 7) {
      std::vector<std::string_view> slice(expected_excl.begin() + 2, expected_excl.begin() + 7);
      require_vec(run({"ZRANGE", "book", "(-10", "10", "BYSCORE", "LIMIT", "2", "5"}), slice,
                  label);
      std::vector<std::string_view> tail(expected_excl.begin() + 5, expected_excl.end());
      require_vec(run({"ZRANGE", "book", "(-10", "10", "BYSCORE", "LIMIT", "5", "-1"}), tail,
                  label);
    }
    std::vector<std::string_view> rev_slice;
    for (const auto& [s, m] : rev) {
      if (s >= -10.0 && s < 10.0) rev_slice.push_back(m);
    }
    if (rev_slice.size() > 6) rev_slice.resize(6);
    require_vec(run({"ZRANGE", "book", "(10", "-10", "BYSCORE", "REV", "LIMIT", "0", "6"}),
                rev_slice, label);
  };

  verify_queries("after initial seed and mutations");

  // Delete 1000 members to stress leaf merges while keeping size=200 > 128 (indexed).
  for (int i = 0; i < 1000; ++i) {
    const std::string member = "ord:" + std::to_string(i);
    oracle.erase(member);
    RequireInteger(run({"ZREM", "book", member}), 1, "zrem churn");
  }
  verify_queries("after heavy deletion leaf merges (size=200)");

  // Snapshot round-trip must preserve index & identical query results.
  const auto snap = engine.SnapshotSlot(common::SlotForKey("book"));
  const std::string encoded = repl::EncodeSnapshotPayload(snap.map);
  const auto decoded = repl::DecodeSnapshotPayload(encoded);
  test::Require(decoded.has_value(), "snapshot decodes");
  const cache::RedisObject* restored = decoded->Find(cache::PackedString("book"));
  test::Require(restored != nullptr && restored->ZSet() != nullptr &&
                    restored->ZSet()->HasScoreIndex() && restored->ZSet()->Size() == 201,
                "snapshot restores ScoreBTree index");

  // Delete down to 80 members (<= 128) -> demotes score index cleanly.
  for (int i = 1000; i < 1120; ++i) {
    const std::string member = "ord:" + std::to_string(i);
    oracle.erase(member);
    RequireInteger(run({"ZREM", "book", member}), 1, "zrem demote");
  }
  engine.VisitCollection("book", t0, &cache::RedisObject::ZSet,
                         [&](const cache::ZSetValue* z, bool wt) {
                           test::Require(!wt && z != nullptr && !z->HasScoreIndex(),
                                         "<=128 ZSet drops ScoreBTree index");
                         });
  verify_queries("after demotion to <=128");

  // Verify SetBatchViews duplicate-member idempotency directly on IndexedZSet.
  cache::IndexedZSet dup_z;
  std::vector<std::pair<std::string, double>> seed_items;
  seed_items.reserve(140);
  for (int i = 0; i < 140; ++i) {
    seed_items.emplace_back("m" + std::to_string(i), static_cast<double>(i));
  }
  dup_z = cache::IndexedZSet::FromEntryViews(seed_items.size(), [&](std::size_t i) {
    return std::pair{std::string_view(seed_items[i].first), seed_items[i].second};
  });
  test::Require(dup_z.HasScoreIndex(), "FromEntryViews builds index");
  const std::pair<std::string_view, double> dup_updates[] = {
      {"m5", 500.0}, {"m5", 600.0}, {"mnew", 1.0}, {"mnew", 2.0}, {"m6", 99.0}, {"m6", 6.0}};
  dup_z = dup_z.SetBatchViews(6, [&](std::size_t i) { return dup_updates[i]; });
  test::Require(dup_z.ScoreIndexSize() == dup_z.Size(), "duplicate batch keeps index size");
  test::Require(dup_z.Rank("m5", false).has_value() && *dup_z.FindAs("m5") == 600.0,
                "m5 has final score 600");
  test::Require(dup_z.Rank("mnew", false).has_value() && *dup_z.FindAs("mnew") == 2.0,
                "mnew has final score 2");
  test::Require(dup_z.Rank("m6", false).has_value() && *dup_z.FindAs("m6") == 6.0,
                "m6 restored to 6");

  // Exercise ZRANGE BYLEX on a >128-member ZSet (heap path, REV+LIMIT, and empty match).
  for (int i = 0; i < 150; ++i) {
    const std::string num = std::to_string(i);
    const std::string name = "lex:" + std::string(3 - num.size(), '0') + num;
    RequireInteger(run({"ZADD", "lexbig", "0", name}), 1, "seed large BYLEX zset");
  }
  RequireArrayTexts(run({"ZRANGE", "lexbig", "[lex:010", "[lex:013", "BYLEX"}),
                    {"lex:010", "lex:011", "lex:012", "lex:013"}, "large ZSet BYLEX forward");
  RequireArrayTexts(
      run({"ZRANGE", "lexbig", "[lex:015", "[lex:010", "BYLEX", "REV", "LIMIT", "1", "3"}),
      {"lex:014", "lex:013", "lex:012"}, "large ZSet BYLEX REV LIMIT");
  RequireArrayTexts(run({"ZRANGE", "lexbig", "[zzz", "[zzzz", "BYLEX"}), {},
                    "large ZSet BYLEX empty match");
}
