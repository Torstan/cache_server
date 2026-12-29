#include "command/command_dispatcher.h"

#include <algorithm>
#include <array>
#include <optional>

#include "command/command_handlers.h"
#include "common/hash.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

namespace command {
namespace {

struct CommandSpec {
  std::string_view upper_name;
  const char* lower_name;
  CommandHandler handler;
  DirectCommandHandler direct_handler;
  std::uint8_t min_arity;
  std::uint8_t max_arity;  // 0 = unbounded
  bool even_arity = false;
  bool write_cmd = false;
  bool multi_key = false;
};

// Strictly sorted by upper_name for zero-allocation binary search.
constexpr std::array<CommandSpec, 47> kCommands{{
    {"APPEND", "append", ExecAppend, nullptr, 3, 3, false, true},
    {"DECR", "decr", ExecDecr, ExecDecrDirect, 2, 2, false, true},
    {"DECRBY", "decrby", ExecDecrBy, ExecDecrByDirect, 3, 3, false, true},
    {"DEL", "del", ExecDel, ExecDelDirect, 2, 0, false, true},
    {"EXISTS", "exists", ExecExists, ExecExistsDirect, 2, 0, false, false, true},
    {"EXPIRE", "expire", ExecExpire, nullptr, 3, 3, false, true},
    {"GET", "get", ExecGet, ExecGetDirect, 2, 2},
    {"GETSET", "getset", ExecGetSet, nullptr, 3, 3, false, true},
    {"HDEL", "hdel", ExecHDel, nullptr, 3, 0, false, true},
    {"HEXISTS", "hexists", ExecHExists, ExecHExistsDirect, 3, 3},
    {"HGET", "hget", ExecHGet, ExecHGetDirect, 3, 3},
    {"HGETALL", "hgetall", ExecHGetAll, ExecHGetAllDirect, 2, 2},
    {"HINCRBY", "hincrby", ExecHIncrBy, ExecHIncrByDirect, 4, 4, false, true},
    {"HKEYS", "hkeys", ExecHKeys, nullptr, 2, 2},
    {"HLEN", "hlen", ExecHLen, ExecHLenDirect, 2, 2},
    {"HMGET", "hmget", ExecHMGet, ExecHMGetDirect, 3, 0},
    {"HMSET", "hmset", ExecHMSet, ExecHMSetDirect, 4, 0, true, true},
    {"HSET", "hset", ExecHSet, ExecHSetDirect, 4, 0, true, true},
    {"HSTRLEN", "hstrlen", ExecHStrLen, ExecHStrLenDirect, 3, 3},
    {"HVALS", "hvals", ExecHVals, nullptr, 2, 2},
    {"INCR", "incr", ExecIncr, ExecIncrDirect, 2, 2, false, true},
    {"INCRBY", "incrby", ExecIncrBy, ExecIncrByDirect, 3, 3, false, true},
    {"MGET", "mget", ExecMGet, ExecMGetDirect, 2, 0, false, false, true},
    {"PTTL", "pttl", ExecPTtl, nullptr, 2, 2},
    {"SADD", "sadd", ExecSAdd, ExecSAddDirect, 3, 0, false, true},
    {"SCAN", "scan", ExecScan, nullptr, 2, 0},
    {"SCARD", "scard", ExecSCard, ExecSCardDirect, 2, 2},
    {"SET", "set", ExecSet, ExecSetDirect, 3, 0, false, true},
    {"SETNX", "setnx", ExecSetNx, nullptr, 3, 3, false, true},
    {"SISMEMBER", "sismember", ExecSIsMember, ExecSIsMemberDirect, 3, 3},
    {"SMEMBERS", "smembers", ExecSMembers, nullptr, 2, 2},
    {"SMISMEMBER", "smismember", ExecSMIsMember, nullptr, 3, 0},
    {"SPOP", "spop", ExecSPop, nullptr, 2, 3, false, true},
    {"SRANDMEMBER", "srandmember", ExecSRandMember, nullptr, 2, 3},
    {"SREM", "srem", ExecSRem, nullptr, 3, 0, false, true},
    {"STRLEN", "strlen", ExecStrLen, nullptr, 2, 2},
    {"TTL", "ttl", ExecTtl, nullptr, 2, 2},
    {"TYPE", "type", ExecType, nullptr, 2, 2},
    {"ZADD", "zadd", ExecZAdd, ExecZAddDirect, 4, 0, false, true},
    {"ZCARD", "zcard", ExecZCard, ExecZCardDirect, 2, 2},
    {"ZCOUNT", "zcount", ExecZCount, nullptr, 4, 4},
    {"ZINCRBY", "zincrby", ExecZIncrBy, ExecZIncrByDirect, 4, 4, false, true},
    {"ZRANGE", "zrange", ExecZRange, ExecZRangeDirect, 4, 0},
    {"ZRANK", "zrank", ExecZRank, nullptr, 3, 3},
    {"ZREM", "zrem", ExecZRem, nullptr, 3, 0, false, true},
    {"ZREVRANK", "zrevrank", ExecZRevRank, nullptr, 3, 3},
    {"ZSCORE", "zscore", ExecZScore, ExecZScoreDirect, 3, 3},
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
    buf[i] = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : static_cast<char>(ch);
  }
  const std::string_view key(buf, raw_name.size());
  const auto it = std::lower_bound(
      kCommands.begin(), kCommands.end(), key,
      [](const CommandSpec& spec, std::string_view name) { return spec.upper_name < name; });
  return (it != kCommands.end() && it->upper_name == key) ? &*it : nullptr;
}

template <typename OnError>
const CommandSpec* ResolveCommandWith(const std::vector<std::string_view>& args, bool read_only,
                                      OnError&& on_error) {
  if (args.empty()) {
    on_error(std::string_view("ERR empty command"));
    return nullptr;
  }
  const CommandSpec* spec = FindCommand(args[0]);
  if (spec == nullptr) {
    on_error("ERR unknown command '" + common::ToUpperAscii(args[0]) + "'");
    return nullptr;
  }
  if (read_only && spec->write_cmd) {
    on_error(std::string_view("READONLY replica does not accept writes"));
    return nullptr;
  }
  const std::size_t argc = args.size();
  if (argc < spec->min_arity || (spec->max_arity != 0 && argc > spec->max_arity) ||
      (spec->even_arity && argc % 2 != 0)) {
    on_error(std::string("ERR wrong number of arguments for '") + spec->lower_name + "' command");
    return nullptr;
  }
  return spec;
}

const CommandSpec* ResolveCommand(const std::vector<std::string_view>& args, bool read_only,
                                  protocol::Response* error) {
  return ResolveCommandWith(args, read_only, [&](std::string_view msg) {
    *error = protocol::Response::Error(std::string(msg));
  });
}

}  // namespace

bool CommandDispatcher::IsWriteCommand(std::string_view command) const {
  const CommandSpec* spec = FindCommand(command);
  return spec != nullptr && spec->write_cmd;
}

protocol::Response CommandDispatcher::ExecuteReadOnly(
    const std::vector<std::string_view>& args, cache::CacheEngine& engine, std::uint64_t now_us,
    const std::function<bool(std::size_t)>& can_read) const {
  protocol::Response error;
  const CommandSpec* spec = ResolveCommand(args, true, &error);
  if (spec == nullptr) return error;
  if (spec->handler == ExecScan) return ExecuteScan(args, engine, now_us, can_read);
  const std::size_t end = spec->multi_key ? args.size() : std::size_t{2};
  for (std::size_t i = 1; i < end; ++i) {
    if (!can_read(common::SlotForKey(args[i]))) {
      return protocol::Response::Error("TRYAGAIN slot is syncing");
    }
  }
  return spec->handler(args, engine, now_us);
}

void CommandDispatcher::ExecuteReadOnlyDirect(const std::vector<std::string_view>& args,
                                              cache::CacheEngine& engine, std::uint64_t now_us,
                                              const std::function<bool(std::size_t)>& can_read,
                                              std::string* out) const {
  const CommandSpec* spec = ResolveCommandWith(
      args, true, [&](std::string_view msg) { protocol::AppendErrorFast(msg, out); });
  if (spec == nullptr) return;
  if (spec->handler == ExecScan) {
    protocol::PackResponse(ExecuteScan(args, engine, now_us, can_read), out);
    return;
  }
  const std::size_t end = spec->multi_key ? args.size() : std::size_t{2};
  for (std::size_t i = 1; i < end; ++i) {
    if (!can_read(common::SlotForKey(args[i]))) {
      protocol::AppendErrorFast("TRYAGAIN slot is syncing", out);
      return;
    }
  }
  if (spec->direct_handler != nullptr) {
    spec->direct_handler(args, engine, now_us, out);
    return;
  }
  protocol::PackResponse(spec->handler(args, engine, now_us), out);
}

protocol::Response CommandDispatcher::Execute(const std::vector<std::string>& args,
                                              cache::CacheEngine& engine,
                                              std::uint64_t now_us) const {
  return Execute(std::vector<std::string_view>(args.begin(), args.end()), engine, now_us);
}

protocol::Response CommandDispatcher::Execute(const std::vector<std::string_view>& args,
                                              cache::CacheEngine& engine,
                                              std::uint64_t now_us) const {
  protocol::Response error;
  const CommandSpec* spec = ResolveCommand(args, false, &error);
  if (spec == nullptr) return error;
  return spec->handler(args, engine, now_us);
}

void CommandDispatcher::ExecuteDirect(const std::vector<std::string_view>& args,
                                      cache::CacheEngine& engine, std::uint64_t now_us,
                                      std::string* out) const {
  const CommandSpec* spec = ResolveCommandWith(
      args, false, [&](std::string_view msg) { protocol::AppendErrorFast(msg, out); });
  if (spec == nullptr) return;
  if (spec->direct_handler != nullptr) {
    spec->direct_handler(args, engine, now_us, out);
    return;
  }
  protocol::PackResponse(spec->handler(args, engine, now_us), out);
}

}  // namespace command
