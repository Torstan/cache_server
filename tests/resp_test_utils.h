#pragma once

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/cache_engine.h"
#include "command/command_dispatcher.h"
#include "common/hash.h"
#include "redis/resp.h"
#include "repl/slave_replicator.h"
#include "test_harness.h"

namespace test {

enum class ResponseType : std::uint8_t {
  kSimpleString,
  kError,
  kInteger,
  kBulkString,
  kNullBulkString,
  kArray,
};

struct Response {
  ResponseType type = ResponseType::kNullBulkString;
  std::string text;
  std::int64_t integer = 0;
  std::vector<Response> elements;
};

namespace detail {

inline Response ConvertRespValue(const redis::RespValue& value) {
  Response out;
  switch (value.type) {
    case redis::RespType::kSimpleString:
      out.type = ResponseType::kSimpleString;
      out.text.assign(value.text);
      return out;
    case redis::RespType::kError:
      out.type = ResponseType::kError;
      out.text.assign(value.text);
      return out;
    case redis::RespType::kInteger:
      out.type = ResponseType::kInteger;
      out.integer = value.integer;
      return out;
    case redis::RespType::kBulkString:
      out.type = ResponseType::kBulkString;
      out.text.assign(value.text);
      return out;
    case redis::RespType::kNullBulkString:
      out.type = ResponseType::kNullBulkString;
      return out;
    case redis::RespType::kNullArray:
      throw std::runtime_error("unexpected null array in RESP reply");
    case redis::RespType::kArray:
      out.type = ResponseType::kArray;
      out.elements.reserve(value.element_count);
      for (std::size_t i = 0; i < value.element_count; ++i) {
        out.elements.push_back(ConvertRespValue(value.elements[i]));
      }
      return out;
  }
  throw std::runtime_error("unexpected redis::RespType");
}

}  // namespace detail

inline Response DecodeResp(std::string_view wire) {
  std::size_t cap = 64;
  for (;;) {
    std::vector<redis::RespValue> scratch(cap);
    const redis::RespResult parsed = redis::UnpackOne(wire, scratch.data(), scratch.size());
    if (parsed.status == redis::RespStatus::kNoMemory) {
      cap *= 2;
      continue;
    }
    if (parsed.status != redis::RespStatus::kOk || parsed.value == nullptr ||
        parsed.consumed != wire.size()) {
      throw std::runtime_error(std::string("failed to decode RESP wire reply: ") + parsed.error);
    }
    return detail::ConvertRespValue(*parsed.value);
  }
}

inline Response Exec(const command::CommandDispatcher& dispatcher, cache::CacheEngine& engine,
                     std::uint64_t now_us, const std::vector<std::string_view>& args) {
  std::string wire;
  dispatcher.Execute(args, engine, now_us, &wire);
  return DecodeResp(wire);
}

inline Response Exec(const command::CommandDispatcher& dispatcher, cache::CacheEngine& engine,
                     std::uint64_t now_us, const std::vector<std::string>& args) {
  std::vector<std::string_view> views;
  views.reserve(args.size());
  for (const std::string& arg : args) views.emplace_back(arg);
  return Exec(dispatcher, engine, now_us, views);
}

inline Response Exec(const command::CommandDispatcher& dispatcher, cache::CacheEngine& engine,
                     std::uint64_t now_us, std::initializer_list<std::string_view> args) {
  return Exec(dispatcher, engine, now_us, std::vector<std::string_view>(args));
}

inline Response ReadReplica(repl::SlaveReplicator& replica,
                            const std::vector<std::string_view>& args, std::uint64_t now_us,
                            bool enabled = true) {
  std::string wire;
  replica.ExecuteReadViews(args, now_us, enabled, &wire);
  return DecodeResp(wire);
}

inline Response ReadReplica(repl::SlaveReplicator& replica,
                            std::initializer_list<std::string_view> args,
                            std::uint64_t now_us = 1'000'000, bool enabled = true) {
  return ReadReplica(replica, std::vector<std::string_view>(args), now_us, enabled);
}

inline std::optional<cache::RedisObject> GetObject(const cache::CacheEngine& engine,
                                                   std::string_view key, std::uint64_t now_us) {
  const auto snap = engine.SnapshotSlot(common::SlotForKey(key));
  const cache::RedisObject* found = snap.map.FindAs(key);
  if (found == nullptr || found->IsExpired(now_us)) return std::nullopt;
  return *found;
}

inline void RequireType(const Response& response, ResponseType expected, std::string_view message) {
  Require(response.type == expected, message);
}

inline void RequireInteger(const Response& response, std::int64_t expected,
                           std::string_view message) {
  RequireType(response, ResponseType::kInteger, message);
  Require(response.integer == expected, message);
}

inline void RequireSimpleString(const Response& response, std::string_view expected,
                                std::string_view message) {
  RequireType(response, ResponseType::kSimpleString, message);
  RequireEqual(response.text, expected, message);
}

}  // namespace test
