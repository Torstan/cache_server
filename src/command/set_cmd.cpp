#include "command/command_handlers.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "command/command_util.h"
#include "common/parse_utils.h"

namespace command {
namespace {

constexpr const char* kOutOfRangeError = "ERR value is out of range";

std::mt19937_64& RandomEngine() {
  static thread_local std::mt19937_64 engine(std::random_device{}());
  return engine;
}

std::vector<std::string_view> CollectViews(const cache::SetValue& set) {
  std::vector<std::string_view> views;
  views.reserve(set.Size());
  set.ForEachView([&](std::string_view m) { views.push_back(m); });
  return views;
}

void PickUniqueViews(std::vector<std::string_view>& views, std::size_t count) {
  const std::size_t n = views.size();
  const std::size_t k = std::min(count, n);
  auto& rng = RandomEngine();
  for (std::size_t i = 0; i < k; ++i) {
    std::uniform_int_distribution<std::size_t> dist(i, n - 1);
    std::swap(views[i], views[dist(rng)]);
  }
  views.resize(k);
}

}  // namespace

protocol::Response ExecSAdd(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  std::int64_t added_count = 0;
  bool wrong_type = false;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        static const cache::SetValue kEmptySet;
        const cache::SetValue* current = &kEmptySet;
        std::uint64_t deadline_us = 0;
        if (existing != nullptr) {
          current = existing->Set();
          if (existing->Type() != cache::RedisObjectType::kSet || current == nullptr) {
            wrong_type = true;
            return {false, std::nullopt};
          }
          deadline_us = existing->DeadlineUs();
        }
        if (args.size() == 3) {
          auto next = current->InsertView(args[2]);
          if (!next) return {false, std::nullopt};
          added_count = 1;
          return {true, WithOptionalDeadline(cache::RedisObject::MakeSet(std::move(*next)),
                                             deadline_us)};
        }
        const std::size_t before = current->Size();
        auto next = current->InsertBatchViews(args.size() - 2,
                                              [&](std::size_t i) { return args[2 + i]; });
        added_count = static_cast<std::int64_t>(next.Size() - before);
        if (added_count == 0) return {false, std::nullopt};
        return {true, WithOptionalDeadline(cache::RedisObject::MakeSet(std::move(next)),
                                           deadline_us)};
      },
      [&]() { return MakeRecord("SADD", args); }, now_us);

  return wrong_type ? protocol::Response::Error(kWrongTypeError)
                    : protocol::Response::Integer(added_count);
}

protocol::Response ExecSIsMember(CommandArgsView args, cache::CacheEngine& engine,
                                 std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kSet>(
      engine, args[1], now_us, &cache::RedisObject::Set,
      [&](const cache::SetValue* set) {
        return protocol::Response::Integer(set && set->ContainsAs(args[2]) ? 1 : 0);
      });
}

protocol::Response ExecSRem(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return EraseCollectionMembers<cache::RedisObjectType::kSet>(
      args, engine, now_us, "SREM", &cache::RedisObject::Set,
      &cache::RedisObject::MakeSet);
}

protocol::Response ExecSCard(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kSet>(
      engine, args[1], now_us, &cache::RedisObject::Set,
      [](const cache::SetValue* set) {
        return protocol::Response::Integer(
            set ? static_cast<std::int64_t>(set->Size()) : 0);
      });
}

protocol::Response ExecSMembers(CommandArgsView args, cache::CacheEngine& engine,
                                std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kSet>(
      engine, args[1], now_us, &cache::RedisObject::Set,
      [](const cache::SetValue* set) {
        std::vector<protocol::Response> values;
        if (set) {
          values.reserve(set->Size());
          set->ForEachView([&](std::string_view m) {
            values.push_back(protocol::Response::BulkString(m));
          });
        }
        return protocol::Response::Array(std::move(values));
      });
}

protocol::Response ExecSMIsMember(CommandArgsView args, cache::CacheEngine& engine,
                                  std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kSet>(
      engine, args[1], now_us, &cache::RedisObject::Set,
      [&](const cache::SetValue* set) {
        std::vector<protocol::Response> flags;
        flags.reserve(args.size() - 2);
        for (std::size_t i = 2; i < args.size(); ++i) {
          flags.push_back(
              protocol::Response::Integer(set && set->ContainsAs(args[i]) ? 1 : 0));
        }
        return protocol::Response::Array(std::move(flags));
      });
}

protocol::Response ExecSPop(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  const bool has_count = args.size() == 3;
  std::int64_t parsed_count = 1;
  if (has_count) {
    if (!common::ParseInt64(args[2], &parsed_count) || parsed_count < 0) {
      return protocol::Response::Error(kIntegerError);
    }
    if (parsed_count == 0) {
      return ReadTyped<cache::RedisObjectType::kSet>(
          engine, args[1], now_us, &cache::RedisObject::Set,
          [](const cache::SetValue*) { return protocol::Response::Array({}); });
    }
  }

  bool wrong_type = false;
  std::vector<std::string> picked;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        if (existing == nullptr) return {false, std::nullopt};
        const cache::SetValue* current = existing->Set();
        if (existing->Type() != cache::RedisObjectType::kSet || current == nullptr) {
          wrong_type = true;
          return {false, std::nullopt};
        }
        auto views = CollectViews(*current);
        if (views.empty()) return {false, std::nullopt};

        PickUniqueViews(views, has_count ? static_cast<std::size_t>(parsed_count) : 1);
        picked.reserve(views.size());
        cache::BinlogRecord removal;
        removal.args.reserve(views.size() + 2);
        removal.args.push_back("SREM");
        removal.args.emplace_back(args[1]);
        for (std::string_view m : views) {
          picked.emplace_back(m);
          removal.args.emplace_back(m);
        }
        auto next = current->EraseBatch(views.begin(), views.end());
        if (next.Empty()) return {true, std::nullopt, std::move(removal)};
        return {true,
                WithOptionalDeadline(cache::RedisObject::MakeSet(std::move(next)),
                                     existing->DeadlineUs()),
                std::move(removal)};
      },
      []() { return cache::BinlogRecord{}; }, now_us);

  if (wrong_type) return protocol::Response::Error(kWrongTypeError);
  if (!has_count) {
    return picked.empty() ? protocol::Response::NullBulk()
                          : protocol::Response::BulkString(std::move(picked.front()));
  }
  std::vector<protocol::Response> values;
  values.reserve(picked.size());
  for (auto& m : picked) values.push_back(protocol::Response::BulkString(std::move(m)));
  return protocol::Response::Array(std::move(values));
}

protocol::Response ExecSRandMember(CommandArgsView args, cache::CacheEngine& engine,
                                   std::uint64_t now_us) {
  const bool has_count = args.size() == 3;
  std::int64_t parsed_count = 1;
  if (has_count && !common::ParseInt64(args[2], &parsed_count)) {
    return protocol::Response::Error(kIntegerError);
  }
  if (has_count && parsed_count == std::numeric_limits<std::int64_t>::min()) {
    return protocol::Response::Error(kOutOfRangeError);
  }

  return ReadTyped<cache::RedisObjectType::kSet>(
      engine, args[1], now_us, &cache::RedisObject::Set,
      [&](const cache::SetValue* set) -> protocol::Response {
        if (!set || set->Empty()) {
          return has_count ? protocol::Response::Array({})
                           : protocol::Response::NullBulk();
        }
        auto views = CollectViews(*set);
        if (!has_count) {
          std::uniform_int_distribution<std::size_t> dist(0, views.size() - 1);
          return protocol::Response::BulkString(views[dist(RandomEngine())]);
        }
        if (parsed_count == 0) return protocol::Response::Array({});
        std::vector<protocol::Response> values;
        if (parsed_count > 0) {
          PickUniqueViews(views, static_cast<std::size_t>(parsed_count));
          values.reserve(views.size());
          for (std::string_view m : views) {
            values.push_back(protocol::Response::BulkString(m));
          }
        } else {
          const std::size_t count = static_cast<std::size_t>(-parsed_count);
          values.reserve(count);
          std::uniform_int_distribution<std::size_t> dist(0, views.size() - 1);
          auto& rng = RandomEngine();
          for (std::size_t i = 0; i < count; ++i) {
            values.push_back(protocol::Response::BulkString(views[dist(rng)]));
          }
        }
        return protocol::Response::Array(std::move(values));
      });
}

}  // namespace command
