#include "command/command_handlers.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "command/command_util.h"
#include "common/parse_utils.h"

namespace command {
namespace {

protocol::Response ExecHashSet(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us, std::string_view cmd_name,
                               bool return_ok) {
  std::int64_t added = 0;
  bool wrong_type = false;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        static const cache::HashValue kEmptyHash;
        const cache::HashValue* current = &kEmptyHash;
        std::uint64_t deadline_us = 0;
        if (existing != nullptr) {
          current = existing->Hash();
          if (existing->Type() != cache::RedisObjectType::kHash || current == nullptr) {
            wrong_type = true;
            return {false, std::nullopt};
          }
          deadline_us = existing->DeadlineUs();
        }
        const std::size_t before = current->Size();
        cache::HashValue next =
            args.size() == 4
                ? current->SetView(args[2], args[3])
                : current->SetBatchViews((args.size() - 2) / 2, [&](std::size_t i) {
                    return std::pair{args[2 + 2 * i], args[3 + 2 * i]};
                  });
        added = static_cast<std::int64_t>(next.Size() - before);
        return {true, WithOptionalDeadline(cache::RedisObject::MakeHash(std::move(next)),
                                           deadline_us)};
      },
      [&]() { return MakeRecord(cmd_name, args); }, now_us);

  if (wrong_type) return protocol::Response::Error(kWrongTypeError);
  return return_ok ? protocol::Response::SimpleString("OK")
                   : protocol::Response::Integer(added);
}

template <typename Emit>
protocol::Response CollectHash(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us, std::size_t per_entry,
                               Emit&& emit) {
  return ReadTyped<cache::RedisObjectType::kHash>(
      engine, args[1], now_us, &cache::RedisObject::Hash,
      [&](const cache::HashValue* hash) {
        std::vector<protocol::Response> values;
        if (hash) {
          values.reserve(hash->Size() * per_entry);
          hash->ForEachView([&](std::string_view field, std::string_view value) {
            emit(values, field, value);
          });
        }
        return protocol::Response::Array(std::move(values));
      });
}

}  // namespace

protocol::Response ExecHSet(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return ExecHashSet(args, engine, now_us, "HSET", false);
}

protocol::Response ExecHMSet(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return ExecHashSet(args, engine, now_us, "HMSET", true);
}

protocol::Response ExecHGet(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kHash>(
      engine, args[1], now_us, &cache::RedisObject::Hash,
      [&](const cache::HashValue* hash) {
        const auto found = hash ? hash->FindView(args[2]) : std::nullopt;
        return found ? protocol::Response::BulkString(*found)
                     : protocol::Response::NullBulk();
      });
}

protocol::Response ExecHDel(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return EraseCollectionMembers<cache::RedisObjectType::kHash>(
      args, engine, now_us, "HDEL", &cache::RedisObject::Hash,
      &cache::RedisObject::MakeHash);
}

protocol::Response ExecHExists(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kHash>(
      engine, args[1], now_us, &cache::RedisObject::Hash,
      [&](const cache::HashValue* hash) {
        return protocol::Response::Integer(hash && hash->ContainsAs(args[2]) ? 1 : 0);
      });
}

protocol::Response ExecHLen(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kHash>(
      engine, args[1], now_us, &cache::RedisObject::Hash,
      [](const cache::HashValue* hash) {
        return protocol::Response::Integer(
            hash ? static_cast<std::int64_t>(hash->Size()) : 0);
      });
}

protocol::Response ExecHStrLen(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kHash>(
      engine, args[1], now_us, &cache::RedisObject::Hash,
      [&](const cache::HashValue* hash) {
        const auto found = hash ? hash->FindView(args[2]) : std::nullopt;
        return protocol::Response::Integer(
            found ? static_cast<std::int64_t>(found->size()) : 0);
      });
}

protocol::Response ExecHMGet(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kHash>(
      engine, args[1], now_us, &cache::RedisObject::Hash,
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

protocol::Response ExecHGetAll(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  return CollectHash(args, engine, now_us, 2,
                     [](auto& values, std::string_view field, std::string_view value) {
                       values.push_back(protocol::Response::BulkString(field));
                       values.push_back(protocol::Response::BulkString(value));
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
  std::int64_t increment = 0;
  if (!common::ParseInt64(args[3], &increment)) {
    return protocol::Response::Error(kIntegerError);
  }

  const char* error = nullptr;
  std::int64_t result = 0;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        static const cache::HashValue kEmptyHash;
        const cache::HashValue* current = &kEmptyHash;
        std::uint64_t deadline_us = 0;
        if (existing != nullptr) {
          current = existing->Hash();
          if (existing->Type() != cache::RedisObjectType::kHash || current == nullptr) {
            error = kWrongTypeError;
            return {false, std::nullopt};
          }
          deadline_us = existing->DeadlineUs();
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
        const std::string encoded = std::to_string(result);
        return {true,
                WithOptionalDeadline(
                    cache::RedisObject::MakeHash(current->SetView(args[2], encoded)),
                    deadline_us)};
      },
      [&]() { return MakeRecord("HINCRBY", args); }, now_us);

  return error ? protocol::Response::Error(error)
               : protocol::Response::Integer(result);
}

}  // namespace command
