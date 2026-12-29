#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

#include "cache/cache_engine.h"
#include "protocol/response.h"

namespace command {

using CommandArgsView = const std::vector<std::string_view>&;
using CommandHandler = protocol::Response (*)(CommandArgsView, cache::CacheEngine&, std::uint64_t);
using DirectCommandHandler = void (*)(CommandArgsView, cache::CacheEngine&, std::uint64_t,
                                      std::string*);

// Direct zero-copy RESP2 serializers for hot-path commands.
void ExecGetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                   std::string* out);
void ExecMGetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out);
void ExecSetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                   std::string* out);
void ExecIncrDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out);
void ExecDecrDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out);
void ExecIncrByDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                      std::string* out);
void ExecDecrByDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                      std::string* out);
void ExecHGetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out);
void ExecHMGetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out);
void ExecHGetAllDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out);
void ExecHSetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out);
void ExecHMSetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out);
void ExecHExistsDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out);
void ExecHLenDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out);
void ExecHStrLenDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out);
void ExecHIncrByDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out);
void ExecSIsMemberDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                         std::string* out);
void ExecSCardDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out);
void ExecSAddDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out);
void ExecZScoreDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                      std::string* out);
void ExecZCardDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out);
void ExecZAddDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out);
void ExecZIncrByDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out);
void ExecZRangeDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                      std::string* out);
void ExecExistsDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                      std::string* out);
void ExecDelDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                   std::string* out);

// String commands
protocol::Response ExecSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecMGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecSetNx(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us);
protocol::Response ExecGetSet(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);
protocol::Response ExecStrLen(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);
protocol::Response ExecAppend(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);
protocol::Response ExecIncr(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecDecr(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecIncrBy(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);
protocol::Response ExecDecrBy(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);

// Hash commands
protocol::Response ExecHSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecHGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecHDel(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecHExists(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us);
protocol::Response ExecHLen(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecHStrLen(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us);
protocol::Response ExecHMGet(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us);
protocol::Response ExecHMSet(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us);
protocol::Response ExecHGetAll(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us);
protocol::Response ExecHKeys(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us);
protocol::Response ExecHVals(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us);
protocol::Response ExecHIncrBy(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us);

// Set commands
protocol::Response ExecSAdd(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecSIsMember(CommandArgsView args, cache::CacheEngine& engine,
                                 std::uint64_t now_us);
protocol::Response ExecSRem(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecSCard(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us);
protocol::Response ExecSMembers(CommandArgsView args, cache::CacheEngine& engine,
                                std::uint64_t now_us);
protocol::Response ExecSMIsMember(CommandArgsView args, cache::CacheEngine& engine,
                                  std::uint64_t now_us);
protocol::Response ExecSPop(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecSRandMember(CommandArgsView args, cache::CacheEngine& engine,
                                   std::uint64_t now_us);

// ZSet commands
protocol::Response ExecZAdd(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecZScore(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);
protocol::Response ExecZRem(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecZCard(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us);
protocol::Response ExecZRank(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us);
protocol::Response ExecZRevRank(CommandArgsView args, cache::CacheEngine& engine,
                                std::uint64_t now_us);
protocol::Response ExecZCount(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);
protocol::Response ExecZIncrBy(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us);
protocol::Response ExecZRange(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);

// Key & Scan commands
protocol::Response ExecExists(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);
protocol::Response ExecType(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecPTtl(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecScan(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecDel(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecExpire(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us);
protocol::Response ExecTtl(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us);
protocol::Response ExecuteScan(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us,
                               const std::function<bool(std::size_t)>& can_read);

}  // namespace command
