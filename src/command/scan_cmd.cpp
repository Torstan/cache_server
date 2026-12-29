#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "command/command_handlers.h"
#include "command/command_util.h"
#include "common/glob_match.h"
#include "common/parse_utils.h"

namespace command {
namespace {

constexpr std::size_t kDefaultCount = 1000;

struct ScanOptions {
  std::size_t cursor = 0;
  std::size_t count = kDefaultCount;
  std::optional<std::string_view> match;
  std::optional<cache::RedisObjectType> type;
};

bool ParseNonNegativeSize(std::string_view text, std::size_t* out) {
  std::int64_t parsed = 0;
  if (!common::ParseInt64(text, &parsed) || parsed < 0) return false;
  *out = static_cast<std::size_t>(parsed);
  return true;
}

std::optional<cache::RedisObjectType> ParseTypeFilter(std::string_view text) {
  if (common::EqualsIgnoreCaseAscii(text, "STRING")) return cache::RedisObjectType::kString;
  if (common::EqualsIgnoreCaseAscii(text, "HASH")) return cache::RedisObjectType::kHash;
  if (common::EqualsIgnoreCaseAscii(text, "SET")) return cache::RedisObjectType::kSet;
  if (common::EqualsIgnoreCaseAscii(text, "ZSET")) return cache::RedisObjectType::kZSet;
  return std::nullopt;
}

const char* ParseOptions(CommandArgsView args, cache::CacheEngine& engine, ScanOptions* options) {
  if (!ParseNonNegativeSize(args[1], &options->cursor)) return kIntegerError;
  if (options->cursor >= engine.SlotCount()) return "ERR invalid cursor";

  for (std::size_t i = 2; i < args.size(); i += 2) {
    const std::string_view option = args[i];
    if (common::EqualsIgnoreCaseAscii(option, "COUNT")) {
      if (i + 1 >= args.size() || !ParseNonNegativeSize(args[i + 1], &options->count)) {
        return kIntegerError;
      }
      if (options->count == 0) return kSyntaxError;
    } else if (common::EqualsIgnoreCaseAscii(option, "MATCH") && i + 1 < args.size()) {
      options->match = args[i + 1];
    } else if (common::EqualsIgnoreCaseAscii(option, "TYPE") && i + 1 < args.size()) {
      options->type = ParseTypeFilter(args[i + 1]);
      if (!options->type) return kSyntaxError;
    } else {
      return kSyntaxError;
    }
  }
  return nullptr;
}

}  // namespace

protocol::Response ExecScan(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return ExecuteScan(args, engine, now_us, {});
}

protocol::Response ExecuteScan(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us,
                               const std::function<bool(std::size_t)>& can_read) {
  ScanOptions options;
  if (const char* error = ParseOptions(args, engine, &options)) {
    return protocol::Response::Error(error);
  }

  std::vector<protocol::Response> keys;
  std::size_t scanned_keys = 0;
  std::size_t slot = options.cursor;
  while (slot < engine.SlotCount()) {
    if (can_read && !can_read(slot)) {
      return protocol::Response::Error("TRYAGAIN slot is syncing");
    }
    engine.ForEachLiveObjectInSlot(
        slot, now_us, [&](const cache::PackedString& key, const cache::RedisObject& object) {
          ++scanned_keys;
          if ((!options.type || object.Type() == *options.type) &&
              (!options.match || common::GlobMatch(*options.match, key.View()))) {
            keys.push_back(protocol::Response::BulkString(key.View()));
          }
        });
    ++slot;
    if (scanned_keys >= options.count) break;
  }

  const std::size_t next_cursor = slot >= engine.SlotCount() ? 0 : slot;
  std::vector<protocol::Response> result;
  result.reserve(2);
  result.push_back(protocol::Response::BulkString(std::to_string(next_cursor)));
  result.push_back(protocol::Response::Array(std::move(keys)));
  return protocol::Response::Array(std::move(result));
}

}  // namespace command
