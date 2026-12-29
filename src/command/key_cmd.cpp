#include "command/command_handlers.h"
#include "command/command_util.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

namespace command {
namespace {

constexpr std::uint64_t kMicrosPerSecond = 1'000'000ULL;
constexpr std::uint64_t kMicrosPerMillisecond = 1000ULL;

void RemainingTtl(const cache::CacheEngine& engine, std::string_view key, std::uint64_t now_us,
                  std::uint64_t unit_us, std::string* out) {
  const auto meta = engine.LookupMeta(key, now_us);
  if (!meta.exists) {
    protocol::AppendIntegerFast(-2, out);
    return;
  }
  if (meta.deadline_us == 0) {
    protocol::AppendIntegerFast(-1, out);
    return;
  }
  protocol::AppendIntegerFast(static_cast<std::int64_t>((meta.deadline_us - now_us) / unit_us),
                              out);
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

void ExecExists(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out) {
  protocol::AppendIntegerFast(engine.CountLiveKeys(args.data() + 1, args.size() - 1, now_us), out);
}

void ExecType(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  const auto meta = engine.LookupMeta(args[1], now_us);
  protocol::AppendSimpleStringFast(meta.exists ? TypeName(meta.type) : "none", out);
}

void ExecPTtl(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  RemainingTtl(engine, args[1], now_us, kMicrosPerMillisecond, out);
}

void ExecDel(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
             std::string* out) {
  std::int64_t deleted = 0;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (engine.Del(args[i], now_us).changed) ++deleted;
  }
  protocol::AppendIntegerFast(deleted, out);
}

void ExecExpire(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out) {
  std::int64_t seconds = 0;
  if (!common::ParseInt64(args[2], &seconds)) {
    protocol::AppendErrorFast(kIntegerError, out);
    return;
  }
  protocol::AppendIntegerFast(engine.Expire(args[1], seconds, now_us) ? 1 : 0, out);
}

void ExecTtl(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
             std::string* out) {
  RemainingTtl(engine, args[1], now_us, kMicrosPerSecond, out);
}

}  // namespace command
