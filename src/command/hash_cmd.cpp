#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "command/command_handlers.h"
#include "command/command_util.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

namespace command {
namespace {

struct HashSetOutcome {
  std::int64_t added = 0;
  bool wrong_type = false;
};

HashSetOutcome ExecHashSetCore(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  HashSetOutcome outcome;
  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::uint64_t deadline_us = 0;
        const auto* current = CurrentOrEmpty(existing, &cache::RedisObject::Hash, &deadline_us);
        if (current == nullptr) {
          outcome.wrong_type = true;
          return {false, std::nullopt};
        }
        const std::size_t before = current->Size();
        cache::HashValue next =
            args.size() == 4 ? current->SetView(args[2], args[3])
                             : current->SetBatchViews((args.size() - 2) / 2, [&](std::size_t i) {
                                 return std::pair{args[2 + 2 * i], args[3 + 2 * i]};
                               });
        outcome.added = static_cast<std::int64_t>(next.Size() - before);
        return {true,
                WithOptionalDeadline(cache::RedisObject::MakeHash(std::move(next)), deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);
  return outcome;
}

protocol::Response ExecHashSet(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us, bool return_ok) {
  const HashSetOutcome outcome = ExecHashSetCore(args, engine, now_us);
  if (outcome.wrong_type) return protocol::Response::Error(kWrongTypeError);
  return return_ok ? protocol::Response::SimpleString("OK")
                   : protocol::Response::Integer(outcome.added);
}

void ExecHashSetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       bool return_ok, std::string* out) {
  const HashSetOutcome outcome = ExecHashSetCore(args, engine, now_us);
  if (outcome.wrong_type) {
    protocol::AppendErrorFast(kWrongTypeError, out);
  } else if (return_ok) {
    protocol::AppendOkRun(1, out);
  } else {
    protocol::AppendIntegerFast(outcome.added, out);
  }
}

const char* ExecHIncrByCore(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                            std::int64_t* result_out) {
  std::int64_t increment = 0;
  if (!common::ParseInt64(args[3], &increment)) {
    return kIntegerError;
  }

  const char* error = nullptr;
  std::int64_t result = 0;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::uint64_t deadline_us = 0;
        const auto* current = CurrentOrEmpty(existing, &cache::RedisObject::Hash, &deadline_us);
        if (current == nullptr) {
          error = kWrongTypeError;
          return {false, std::nullopt};
        }
        std::int64_t current_val = 0;
        if (const auto found = current->FindView(args[2]);
            found && !common::ParseInt64(*found, &current_val)) {
          error = kIntegerError;
          return {false, std::nullopt};
        }
        if (!CheckedAddInt64(current_val, increment, &result)) {
          error = kOverflowError;
          return {false, std::nullopt};
        }
        char buf[32];
        const std::string_view encoded = common::FormatInt64ToBuffer(result, buf, sizeof(buf));
        return {true,
                WithOptionalDeadline(
                    cache::RedisObject::MakeHash(current->SetView(args[2], encoded)), deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  *result_out = result;
  return error;
}

template <typename Emit>
protocol::Response CollectHash(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us, std::size_t per_entry, Emit&& emit) {
  return ReadTyped(
      engine, args[1], now_us, &cache::RedisObject::Hash, [&](const cache::HashValue* hash) {
        std::vector<protocol::Response> values;
        if (hash) {
          values.reserve(hash->Size() * per_entry);
          hash->ForEachView(
              [&](std::string_view field, std::string_view value) { emit(values, field, value); });
        }
        return protocol::Response::Array(std::move(values));
      });
}

}  // namespace

protocol::Response ExecHSet(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return ExecHashSet(args, engine, now_us, false);
}

void ExecHSetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out) {
  ExecHashSetDirect(args, engine, now_us, false, out);
}

protocol::Response ExecHMSet(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return ExecHashSet(args, engine, now_us, true);
}

void ExecHMSetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out) {
  ExecHashSetDirect(args, engine, now_us, true, out);
}

protocol::Response ExecHGet(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return ReadTyped(
      engine, args[1], now_us, &cache::RedisObject::Hash, [&](const cache::HashValue* hash) {
        const auto found = hash ? hash->FindView(args[2]) : std::nullopt;
        return found ? protocol::Response::BulkString(*found) : protocol::Response::NullBulk();
      });
}

void ExecHGetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out) {
  VisitTypedDirect(engine, args[1], now_us, &cache::RedisObject::Hash, out,
                   [&](const cache::HashValue* hash) {
                     const auto found = hash ? hash->FindView(args[2]) : std::nullopt;
                     if (found) {
                       protocol::AppendBulkStringFast(*found, out);
                     } else {
                       protocol::AppendNullBulkFast(out);
                     }
                   });
}

protocol::Response ExecHDel(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return EraseCollectionMembers(args, engine, now_us, &cache::RedisObject::Hash,
                                &cache::RedisObject::MakeHash);
}

protocol::Response ExecHExists(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  return CollectionContains(args, engine, now_us, &cache::RedisObject::Hash);
}

void ExecHExistsDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out) {
  CollectionContainsDirect(args, engine, now_us, &cache::RedisObject::Hash, out);
}

protocol::Response ExecHLen(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return CollectionSize(args, engine, now_us, &cache::RedisObject::Hash);
}

void ExecHLenDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out) {
  CollectionSizeDirect(args, engine, now_us, &cache::RedisObject::Hash, out);
}

protocol::Response ExecHStrLen(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  return ReadTyped(
      engine, args[1], now_us, &cache::RedisObject::Hash, [&](const cache::HashValue* hash) {
        const auto found = hash ? hash->FindView(args[2]) : std::nullopt;
        return protocol::Response::Integer(found ? static_cast<std::int64_t>(found->size()) : 0);
      });
}

void ExecHStrLenDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out) {
  VisitTypedDirect(
      engine, args[1], now_us, &cache::RedisObject::Hash, out, [&](const cache::HashValue* hash) {
        const auto found = hash ? hash->FindView(args[2]) : std::nullopt;
        protocol::AppendIntegerFast(found ? static_cast<std::int64_t>(found->size()) : 0, out);
      });
}

protocol::Response ExecHMGet(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return ReadTyped(engine, args[1], now_us, &cache::RedisObject::Hash,
                   [&](const cache::HashValue* hash) {
                     std::vector<protocol::Response> values;
                     values.reserve(args.size() - 2);
                     for (std::size_t i = 2; i < args.size(); ++i) {
                       const auto found = hash ? hash->FindView(args[i]) : std::nullopt;
                       values.push_back(found ? protocol::Response::BulkString(*found)
                                              : protocol::Response::NullBulk());
                     }
                     return protocol::Response::Array(std::move(values));
                   });
}

void ExecHMGetDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out) {
  VisitTypedDirect(engine, args[1], now_us, &cache::RedisObject::Hash, out,
                   [&](const cache::HashValue* hash) {
                     protocol::AppendArrayHeaderFast(args.size() - 2, out);
                     for (std::size_t i = 2; i < args.size(); ++i) {
                       const auto found = hash ? hash->FindView(args[i]) : std::nullopt;
                       if (found) {
                         protocol::AppendBulkStringFast(*found, out);
                       } else {
                         protocol::AppendNullBulkFast(out);
                       }
                     }
                   });
}

protocol::Response ExecHGetAll(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  return CollectHash(args, engine, now_us, 2,
                     [](auto& values, std::string_view field, std::string_view value) {
                       values.push_back(protocol::Response::BulkString(field));
                       values.push_back(protocol::Response::BulkString(value));
                     });
}

void ExecHGetAllDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out) {
  VisitTypedDirect(engine, args[1], now_us, &cache::RedisObject::Hash, out,
                   [out](const cache::HashValue* hash) {
                     if (hash == nullptr) {
                       protocol::AppendArrayHeaderFast(0, out);
                       return;
                     }
                     protocol::AppendArrayHeaderFast(hash->Size() * 2, out);
                     hash->ForEachView([out](std::string_view field, std::string_view value) {
                       protocol::AppendBulkStringFast(field, out);
                       protocol::AppendBulkStringFast(value, out);
                     });
                   });
}

protocol::Response ExecHKeys(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return CollectHash(args, engine, now_us, 1,
                     [](auto& values, std::string_view field, std::string_view) {
                       values.push_back(protocol::Response::BulkString(field));
                     });
}

protocol::Response ExecHVals(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return CollectHash(args, engine, now_us, 1,
                     [](auto& values, std::string_view, std::string_view value) {
                       values.push_back(protocol::Response::BulkString(value));
                     });
}

protocol::Response ExecHIncrBy(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  std::int64_t result = 0;
  const char* error = ExecHIncrByCore(args, engine, now_us, &result);
  return error ? protocol::Response::Error(error) : protocol::Response::Integer(result);
}

void ExecHIncrByDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out) {
  std::int64_t result = 0;
  const char* error = ExecHIncrByCore(args, engine, now_us, &result);
  if (error != nullptr) {
    protocol::AppendErrorFast(error, out);
  } else {
    protocol::AppendIntegerFast(result, out);
  }
}

}  // namespace command
