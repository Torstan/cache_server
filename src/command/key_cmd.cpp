#include "command/command_handlers.h"

#include <limits>

#include "command/command_util.h"
#include "common/parse_utils.h"

namespace command {
namespace {

constexpr std::uint64_t kMicrosPerMillisecond = 1000ULL;

const char* TypeName(cache::RedisObjectType type) {
  switch (type) {
    case cache::RedisObjectType::kString: return "string";
    case cache::RedisObjectType::kHash: return "hash";
    case cache::RedisObjectType::kSet: return "set";
    case cache::RedisObjectType::kZSet: return "zset";
  }
  return "none";
}

}  // namespace

protocol::Response ExecExists(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  std::int64_t count = 0;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (engine.Get(args[i], now_us).has_value()) ++count;
  }
  return protocol::Response::Integer(count);
}

protocol::Response ExecType(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  const auto object = engine.Get(args[1], now_us);
  return protocol::Response::SimpleString(object ? TypeName(object->Type()) : "none");
}

protocol::Response ExecPTtl(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  const auto object = engine.Get(args[1], now_us);
  if (!object) return protocol::Response::Integer(-2);
  if (object->DeadlineUs() == 0) return protocol::Response::Integer(-1);
  const std::uint64_t ms = (object->DeadlineUs() - now_us) / kMicrosPerMillisecond;
  const auto max_i64 = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  return protocol::Response::Integer(
      static_cast<std::int64_t>(ms > max_i64 ? max_i64 : ms));
}

protocol::Response ExecDel(CommandArgsView args, cache::CacheEngine& engine,
                           std::uint64_t now_us) {
  std::int64_t deleted = 0;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (engine.Del(args[i], now_us).changed) ++deleted;
  }
  return protocol::Response::Integer(deleted);
}

protocol::Response ExecExpire(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  std::int64_t seconds = 0;
  if (!common::ParseInt64(args[2], &seconds)) {
    return protocol::Response::Error(kIntegerError);
  }
  return protocol::Response::Integer(engine.Expire(args[1], seconds, now_us) ? 1 : 0);
}

protocol::Response ExecTtl(CommandArgsView args, cache::CacheEngine& engine,
                           std::uint64_t now_us) {
  return protocol::Response::Integer(engine.Ttl(args[1], now_us));
}

}  // namespace command
