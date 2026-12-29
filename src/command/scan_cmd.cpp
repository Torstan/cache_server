#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "command/command_handlers.h"
#include "command/command_util.h"
#include "common/glob_match.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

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

void ExecScan(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  ExecuteScan(args, engine, now_us, {}, out);
}

void ExecuteScan(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 const std::function<bool(std::size_t)>& can_read, std::string* out) {
  ScanOptions options;
  if (const char* error = ParseOptions(args, engine, &options)) {
    protocol::AppendErrorFast(error, out);
    return;
  }

  std::vector<std::string> keys;
  std::size_t scanned_keys = 0;
  std::size_t slot = options.cursor;
  while (slot < engine.SlotCount()) {
    if (can_read && !can_read(slot)) {
      protocol::AppendErrorFast("TRYAGAIN slot is syncing", out);
      return;
    }
    engine.ForEachLiveKeyTypeInSlot(
        slot, now_us, [&](std::string_view key, cache::RedisObjectType type) {
          ++scanned_keys;
          if ((!options.type || type == *options.type) &&
              (!options.match || common::GlobMatch(*options.match, key))) {
            keys.emplace_back(key);
          }
        });
    ++slot;
    if (scanned_keys >= options.count) break;
  }

  const std::size_t next_cursor = slot >= engine.SlotCount() ? 0 : slot;
  protocol::AppendArrayHeaderFast(2, out);
  char cursor_buf[32];
  protocol::AppendBulkStringFast(common::FormatInt64ToBuffer(static_cast<std::int64_t>(next_cursor),
                                                             cursor_buf, sizeof(cursor_buf)),
                                 out);
  protocol::AppendArrayHeaderFast(keys.size(), out);
  for (const std::string& key : keys) {
    protocol::AppendBulkStringFast(key, out);
  }
}

}  // namespace command
