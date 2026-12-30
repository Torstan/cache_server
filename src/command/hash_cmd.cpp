#include <array>
#include <cstdint>
#include <string>
#include <utility>

#include "command/command_handlers.h"
#include "command/command_util.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

namespace command {
namespace {

void ExecHashSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 bool return_ok, std::string* out) {
  std::int64_t added = 0;
  bool wrong_type = false;
  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::uint64_t deadline_us = 0;
        const auto* current = CurrentOrEmpty(existing, &cache::RedisObject::Hash, &deadline_us);
        if (current == nullptr) {
          wrong_type = true;
          return {false, std::nullopt};
        }
        const std::size_t before = current->Size();
        cache::HashValue next =
            args.size() == 4 ? current->SetView(args[2], args[3])
                             : current->SetBatchViews((args.size() - 2) / 2, [&](std::size_t i) {
                                 return std::pair{args[2 + 2 * i], args[3 + 2 * i]};
                               });
        added = static_cast<std::int64_t>(next.Size() - before);
        return {true,
                WithOptionalDeadline(cache::RedisObject::MakeHash(std::move(next)), deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  if (wrong_type) {
    protocol::AppendErrorFast(kWrongTypeError, out);
  } else if (return_ok) {
    protocol::AppendOkRun(1, out);
  } else {
    protocol::AppendIntegerFast(added, out);
  }
}

template <typename Emit>
void CollectHash(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::size_t per_entry, std::string* out, Emit&& emit) {
  VisitTyped(
      engine, args[1], now_us, &cache::RedisObject::Hash, out, [&](const cache::HashValue* hash) {
        if (hash == nullptr) {
          protocol::AppendArrayHeaderFast(0, out);
          return;
        }
        protocol::AppendArrayHeaderFast(hash->Size() * per_entry, out);
        hash->ForEachView(
            [&](std::string_view field, std::string_view value) { emit(field, value, out); });
      });
}

}  // namespace

void ExecHSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  ExecHashSet(args, engine, now_us, false, out);
}

void ExecHMSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out) {
  ExecHashSet(args, engine, now_us, true, out);
}

void ExecHGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  VisitTyped(engine, args[1], now_us, &cache::RedisObject::Hash, out,
             [&](const cache::HashValue* hash) {
               const auto found = hash ? hash->FindView(args[2]) : std::nullopt;
               if (found) {
                 protocol::AppendBulkStringFast(*found, out);
               } else {
                 protocol::AppendNullBulkFast(out);
               }
             });
}

void ExecHDel(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  EraseCollectionMembers(args, engine, now_us, &cache::RedisObject::Hash,
                         &cache::RedisObject::MakeHash, out);
}

void ExecHExists(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::string* out) {
  CollectionContains(args, engine, now_us, &cache::RedisObject::Hash, out);
}

void ExecHLen(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  CollectionSize(args, engine, now_us, &cache::RedisObject::Hash, out);
}

void ExecHStrLen(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::string* out) {
  VisitTyped(
      engine, args[1], now_us, &cache::RedisObject::Hash, out, [&](const cache::HashValue* hash) {
        const auto found = hash ? hash->FindView(args[2]) : std::nullopt;
        protocol::AppendIntegerFast(found ? static_cast<std::int64_t>(found->size()) : 0, out);
      });
}

void ExecHMGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out) {
  VisitTyped(engine, args[1], now_us, &cache::RedisObject::Hash, out,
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

void ExecHGetAll(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::string* out) {
  CollectHash(args, engine, now_us, 2, out,
              [](std::string_view field, std::string_view value, std::string* dst) {
                protocol::AppendBulkStringFast(field, dst);
                protocol::AppendBulkStringFast(value, dst);
              });
}

void ExecHKeys(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out) {
  CollectHash(args, engine, now_us, 1, out,
              [](std::string_view field, std::string_view, std::string* dst) {
                protocol::AppendBulkStringFast(field, dst);
              });
}

void ExecHVals(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out) {
  CollectHash(args, engine, now_us, 1, out,
              [](std::string_view, std::string_view value, std::string* dst) {
                protocol::AppendBulkStringFast(value, dst);
              });
}

void ExecHIncrBy(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                 std::string* out) {
  std::int64_t increment = 0;
  if (!common::ParseInt64(args[3], &increment)) {
    protocol::AppendErrorFast(kIntegerError, out);
    return;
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
        if (!common::TryCheckedAddInt64(current_val, increment, &result)) {
          error = kOverflowError;
          return {false, std::nullopt};
        }
        std::array<char, 32> buf;
        const std::string_view encoded = common::FormatInt64ToBuffer(result, buf);
        return {true,
                WithOptionalDeadline(
                    cache::RedisObject::MakeHash(current->SetView(args[2], encoded)), deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  if (error != nullptr) {
    protocol::AppendErrorFast(error, out);
  } else {
    protocol::AppendIntegerFast(result, out);
  }
}

}  // namespace command
