#include "command/command_dispatcher.h"

#include <algorithm>
#include <array>
#include <optional>

#include "command/command_handlers.h"
#include "common/hash.h"
#include "common/parse_utils.h"

namespace command {
namespace {

struct CommandSpec {
  std::string_view upper_name;
  const char* lower_name;
  CommandHandler handler;
  std::uint8_t min_arity;
  std::uint8_t max_arity;  // 0 = unbounded
  bool even_arity = false;
  bool write_cmd = false;
  bool multi_key = false;
};

// Strictly sorted by upper_name for zero-allocation binary search.
constexpr std::array<CommandSpec, 47> kCommands{{
    {"APPEND", "append", ExecAppend, 3, 3, false, true},
    {"DECR", "decr", ExecDecr, 2, 2, false, true},
    {"DECRBY", "decrby", ExecDecrBy, 3, 3, false, true},
    {"DEL", "del", ExecDel, 2, 0, false, true},
    {"EXISTS", "exists", ExecExists, 2, 0, false, false, true},
    {"EXPIRE", "expire", ExecExpire, 3, 3, false, true},
    {"GET", "get", ExecGet, 2, 2},
    {"GETSET", "getset", ExecGetSet, 3, 3, false, true},
    {"HDEL", "hdel", ExecHDel, 3, 0, false, true},
    {"HEXISTS", "hexists", ExecHExists, 3, 3},
    {"HGET", "hget", ExecHGet, 3, 3},
    {"HGETALL", "hgetall", ExecHGetAll, 2, 2},
    {"HINCRBY", "hincrby", ExecHIncrBy, 4, 4, false, true},
    {"HKEYS", "hkeys", ExecHKeys, 2, 2},
    {"HLEN", "hlen", ExecHLen, 2, 2},
    {"HMGET", "hmget", ExecHMGet, 3, 0},
    {"HMSET", "hmset", ExecHMSet, 4, 0, true, true},
    {"HSET", "hset", ExecHSet, 4, 0, true, true},
    {"HSTRLEN", "hstrlen", ExecHStrLen, 3, 3},
    {"HVALS", "hvals", ExecHVals, 2, 2},
    {"INCR", "incr", ExecIncr, 2, 2, false, true},
    {"INCRBY", "incrby", ExecIncrBy, 3, 3, false, true},
    {"MGET", "mget", ExecMGet, 2, 0, false, false, true},
    {"PTTL", "pttl", ExecPTtl, 2, 2},
    {"SADD", "sadd", ExecSAdd, 3, 0, false, true},
    {"SCAN", "scan", ExecScan, 2, 0},
    {"SCARD", "scard", ExecSCard, 2, 2},
    {"SET", "set", ExecSet, 3, 0, false, true},
    {"SETNX", "setnx", ExecSetNx, 3, 3, false, true},
    {"SISMEMBER", "sismember", ExecSIsMember, 3, 3},
    {"SMEMBERS", "smembers", ExecSMembers, 2, 2},
    {"SMISMEMBER", "smismember", ExecSMIsMember, 3, 0},
    {"SPOP", "spop", ExecSPop, 2, 3, false, true},
    {"SRANDMEMBER", "srandmember", ExecSRandMember, 2, 3},
    {"SREM", "srem", ExecSRem, 3, 0, false, true},
    {"STRLEN", "strlen", ExecStrLen, 2, 2},
    {"TTL", "ttl", ExecTtl, 2, 2},
    {"TYPE", "type", ExecType, 2, 2},
    {"ZADD", "zadd", ExecZAdd, 4, 0, false, true},
    {"ZCARD", "zcard", ExecZCard, 2, 2},
    {"ZCOUNT", "zcount", ExecZCount, 4, 4},
    {"ZINCRBY", "zincrby", ExecZIncrBy, 4, 4, false, true},
    {"ZRANGE", "zrange", ExecZRange, 4, 0},
    {"ZRANK", "zrank", ExecZRank, 3, 3},
    {"ZREM", "zrem", ExecZRem, 3, 0, false, true},
    {"ZREVRANK", "zrevrank", ExecZRevRank, 3, 3},
    {"ZSCORE", "zscore", ExecZScore, 3, 3},
}};

constexpr bool CommandsSorted() {
  for (std::size_t i = 1; i < kCommands.size(); ++i) {
    if (!(kCommands[i - 1].upper_name < kCommands[i].upper_name)) return false;
  }
  return true;
}
static_assert(CommandsSorted(), "kCommands must be strictly sorted by upper_name");

const CommandSpec* FindCommand(std::string_view raw_name) {
  if (raw_name.size() > 32) return nullptr;
  char buf[32];
  for (std::size_t i = 0; i < raw_name.size(); ++i) {
    const unsigned char ch = static_cast<unsigned char>(raw_name[i]);
    buf[i] = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A')
                                    : static_cast<char>(ch);
  }
  const std::string_view key(buf, raw_name.size());
  const auto it = std::lower_bound(
      kCommands.begin(), kCommands.end(), key,
      [](const CommandSpec& spec, std::string_view name) {
        return spec.upper_name < name;
      });
  return (it != kCommands.end() && it->upper_name == key) ? &*it : nullptr;
}

std::optional<std::string> CheckArity(const CommandSpec& spec, std::size_t argc) {
  if (argc < spec.min_arity || (spec.max_arity != 0 && argc > spec.max_arity) ||
      (spec.even_arity && argc % 2 != 0)) {
    return std::string("ERR wrong number of arguments for '") + spec.lower_name +
           "' command";
  }
  return std::nullopt;
}

}  // namespace

bool CommandDispatcher::IsWriteCommand(std::string_view command) const {
  const CommandSpec* spec = FindCommand(command);
  return spec != nullptr && spec->write_cmd;
}

protocol::Response CommandDispatcher::ExecuteReadOnly(
    const std::vector<std::string>& args, cache::CacheEngine& engine,
    std::uint64_t now_us, const std::function<bool(std::size_t)>& can_read) const {
  return ExecuteReadOnly(std::vector<std::string_view>(args.begin(), args.end()),
                         engine, now_us, can_read);
}

protocol::Response CommandDispatcher::ExecuteReadOnly(
    const std::vector<std::string_view>& args, cache::CacheEngine& engine,
    std::uint64_t now_us, const std::function<bool(std::size_t)>& can_read) const {
  if (args.empty()) return protocol::Response::Error("ERR empty command");
  const CommandSpec* spec = FindCommand(args[0]);
  if (spec == nullptr) {
    return protocol::Response::Error("ERR unknown command '" +
                                     common::ToUpperAscii(args[0]) + "'");
  }
  if (spec->write_cmd) {
    return protocol::Response::Error("READONLY replica does not accept writes");
  }
  if (auto error = CheckArity(*spec, args.size())) {
    return protocol::Response::Error(*error);
  }
  if (spec->handler == ExecScan) return ExecuteScan(args, engine, now_us, can_read);
  const std::size_t end = spec->multi_key ? args.size() : std::size_t{2};
  for (std::size_t i = 1; i < end; ++i) {
    if (!can_read(common::SlotForKey(args[i]))) {
      return protocol::Response::Error("TRYAGAIN slot is syncing");
    }
  }
  return spec->handler(args, engine, now_us);
}

protocol::Response CommandDispatcher::Execute(
    const std::vector<std::string>& args, cache::CacheEngine& engine,
    std::uint64_t now_us) const {
  return Execute(std::vector<std::string_view>(args.begin(), args.end()), engine, now_us);
}

protocol::Response CommandDispatcher::Execute(
    const std::vector<std::string_view>& args, cache::CacheEngine& engine,
    std::uint64_t now_us) const {
  if (args.empty()) return protocol::Response::Error("ERR empty command");
  const CommandSpec* spec = FindCommand(args[0]);
  if (spec == nullptr) {
    return protocol::Response::Error("ERR unknown command '" +
                                     common::ToUpperAscii(args[0]) + "'");
  }
  if (auto error = CheckArity(*spec, args.size())) {
    return protocol::Response::Error(*error);
  }
  return spec->handler(args, engine, now_us);
}

}  // namespace command
