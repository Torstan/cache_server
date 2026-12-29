#include "command/command_handlers.h"
#include "command/command_util.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

namespace command {
namespace {

constexpr std::uint64_t kMicrosPerSecond = 1'000'000ULL;
constexpr std::uint64_t kMicrosPerMillisecond = 1000ULL;

protocol::Response RemainingTtl(const cache::CacheEngine& engine, std::string_view key,
                                std::uint64_t now_us, std::uint64_t unit_us) {
  const auto meta = engine.LookupMeta(key, now_us);
  if (!meta.exists) return protocol::Response::Integer(-2);
  if (meta.deadline_us == 0) return protocol::Response::Integer(-1);
  return protocol::Response::Integer(
      static_cast<std::int64_t>((meta.deadline_us - now_us) / unit_us));
}

const char* TypeName(cache::RedisObjectType type) {
  switch (type) {
    case cache::RedisObjectType::kString:
      return "string";
    case cache::RedisObjectType::kHash:
      return "hash";
    case cache::RedisObjectType::kSet:
      return "set";
    case cache::RedisObjectType::kZSet:
      return "zset";
  }
  return "none";
}

}  // namespace

protocol::Response ExecExists(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  return protocol::Response::Integer(
      engine.CountLiveKeys(args.data() + 1, args.size() - 1, now_us));
}

void ExecExistsDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                      std::string* out) {
  protocol::AppendIntegerFast(engine.CountLiveKeys(args.data() + 1, args.size() - 1, now_us), out);
}

protocol::Response ExecType(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  const auto meta = engine.LookupMeta(args[1], now_us);
  return protocol::Response::SimpleString(meta.exists ? TypeName(meta.type) : "none");
}

protocol::Response ExecPTtl(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return RemainingTtl(engine, args[1], now_us, kMicrosPerMillisecond);
}

protocol::Response ExecDel(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us) {
  std::int64_t deleted = 0;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (engine.Del(args[i], now_us).changed) ++deleted;
  }
  return protocol::Response::Integer(deleted);
}

void ExecDelDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                   std::string* out) {
  std::int64_t deleted = 0;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (engine.Del(args[i], now_us).changed) ++deleted;
  }
  protocol::AppendIntegerFast(deleted, out);
}

protocol::Response ExecExpire(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  std::int64_t seconds = 0;
  if (!common::ParseInt64(args[2], &seconds)) {
    return protocol::Response::Error(kIntegerError);
  }
  return protocol::Response::Integer(engine.Expire(args[1], seconds, now_us) ? 1 : 0);
}

protocol::Response ExecTtl(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us) {
  return RemainingTtl(engine, args[1], now_us, kMicrosPerSecond);
}

}  // namespace command
