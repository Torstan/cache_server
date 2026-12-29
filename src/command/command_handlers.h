#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "cache/cache_engine.h"

namespace command {

using CommandArgsView = const std::vector<std::string_view>&;
using CommandHandler = void (*)(CommandArgsView, cache::CacheEngine&, std::uint64_t, std::string*);

// String commands
void ExecSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
             std::string* out);
void ExecGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
             std::string* out);
void ExecMGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecSetNx(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out);
void ExecGetSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);
void ExecStrLen(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);
void ExecAppend(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);
void ExecIncr(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecDecr(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecIncrBy(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);
void ExecDecrBy(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);

// Hash commands
void ExecHSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecHGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecHDel(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecHExists(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::string* out);
void ExecHLen(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecHStrLen(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::string* out);
void ExecHMGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out);
void ExecHMSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out);
void ExecHGetAll(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::string* out);
void ExecHKeys(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out);
void ExecHVals(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out);
void ExecHIncrBy(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::string* out);

// Set commands
void ExecSAdd(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecSIsMember(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                   std::string* out);
void ExecSRem(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecSCard(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out);
void ExecSMembers(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                  std::string* out);
void ExecSMIsMember(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out);
void ExecSPop(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecSRandMember(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out);

// ZSet commands
void ExecZAdd(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecZScore(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);
void ExecZRem(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecZCard(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out);
void ExecZRank(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out);
void ExecZRevRank(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                  std::string* out);
void ExecZCount(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);
void ExecZIncrBy(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::string* out);
void ExecZRange(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);

// Key & Scan commands
void ExecExists(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);
void ExecType(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecPTtl(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecScan(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out);
void ExecDel(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
             std::string* out);
void ExecExpire(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out);
void ExecTtl(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
             std::string* out);
void ExecuteScan(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 const std::function<bool(std::size_t)>& can_read, std::string* out);

}  // namespace command
