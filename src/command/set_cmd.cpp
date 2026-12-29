#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "command/command_handlers.h"
#include "command/command_util.h"
#include "common/parse_utils.h"

namespace command {
namespace {

constexpr const char* kOutOfRangeError = "ERR value is out of range";
constexpr std::int64_t kMaxSRandMemberNegativeCount = 1'000'000;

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

struct SAddOutcome {
  std::int64_t added = 0;
  bool wrong_type = false;
};

SAddOutcome ExecSAddCore(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us) {
  SAddOutcome out;
  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::uint64_t deadline_us = 0;
        const auto* current = CurrentOrEmpty(existing, &cache::RedisObject::Set, &deadline_us);
        if (current == nullptr) {
          out.wrong_type = true;
          return {false, std::nullopt};
        }
        if (args.size() == 3) {
          auto next = current->InsertView(args[2]);
          if (!next) return {false, std::nullopt};
          out.added = 1;
          return {true,
                  WithOptionalDeadline(cache::RedisObject::MakeSet(std::move(*next)), deadline_us)};
        }
        const std::size_t before = current->Size();
        auto next =
            current->InsertBatchViews(args.size() - 2, [&](std::size_t i) { return args[2 + i]; });
        out.added = static_cast<std::int64_t>(next.Size() - before);
        if (out.added == 0) return {false, std::nullopt};
        return {true,
                WithOptionalDeadline(cache::RedisObject::MakeSet(std::move(next)), deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);
  return out;
}

}  // namespace

protocol::Response ExecSAdd(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  const SAddOutcome out = ExecSAddCore(args, engine, now_us);
  return out.wrong_type ? protocol::Response::Error(kWrongTypeError)
                        : protocol::Response::Integer(out.added);
}

void ExecSAddDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out) {
  const SAddOutcome res = ExecSAddCore(args, engine, now_us);
  if (res.wrong_type) {
    protocol::AppendErrorFast(kWrongTypeError, out);
  } else {
    protocol::AppendIntegerFast(res.added, out);
  }
}

protocol::Response ExecSIsMember(CommandArgsView args, cache::CacheEngine& engine,
                                 std::uint64_t now_us) {
  return CollectionContains(args, engine, now_us, &cache::RedisObject::Set);
}

void ExecSIsMemberDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                         std::string* out) {
  CollectionContainsDirect(args, engine, now_us, &cache::RedisObject::Set, out);
}

protocol::Response ExecSRem(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return EraseCollectionMembers(args, engine, now_us, &cache::RedisObject::Set,
                                &cache::RedisObject::MakeSet);
}

protocol::Response ExecSCard(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return CollectionSize(args, engine, now_us, &cache::RedisObject::Set);
}

void ExecSCardDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out) {
  CollectionSizeDirect(args, engine, now_us, &cache::RedisObject::Set, out);
}

protocol::Response ExecSMembers(CommandArgsView args, cache::CacheEngine& engine,
                                std::uint64_t now_us) {
  return ReadTyped(
      engine, args[1], now_us, &cache::RedisObject::Set, [](const cache::SetValue* set) {
        std::vector<protocol::Response> values;
        if (set) {
          values.reserve(set->Size());
          set->ForEachView(
              [&](std::string_view m) { values.push_back(protocol::Response::BulkString(m)); });
        }
        return protocol::Response::Array(std::move(values));
      });
}

protocol::Response ExecSMIsMember(CommandArgsView args, cache::CacheEngine& engine,
                                  std::uint64_t now_us) {
  return ReadTyped(
      engine, args[1], now_us, &cache::RedisObject::Set, [&](const cache::SetValue* set) {
        std::vector<protocol::Response> flags;
        flags.reserve(args.size() - 2);
        for (std::size_t i = 2; i < args.size(); ++i) {
          flags.push_back(protocol::Response::Integer(set && set->ContainsAs(args[i]) ? 1 : 0));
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
      return ReadTyped(engine, args[1], now_us, &cache::RedisObject::Set,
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
        if (current == nullptr) {
          wrong_type = true;
          return {false, std::nullopt};
        }
        auto views = CollectViews(*current);
        if (views.empty()) return {false, std::nullopt};

        PickUniqueViews(views, has_count ? static_cast<std::size_t>(parsed_count) : 1);
        picked.reserve(views.size());
        for (std::string_view m : views) picked.emplace_back(m);
        auto next = current->EraseBatch(views.begin(), views.end());
        cache::BinlogRecord removal;
        if (next.Empty()) {
          removal.args = {"DEL", std::string(args[1])};
          return {true, std::nullopt, std::move(removal)};
        }
        removal.args.reserve(picked.size() + 2);
        removal.args.push_back("SREM");
        removal.args.emplace_back(args[1]);
        for (const std::string& m : picked) removal.args.push_back(m);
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
  if (has_count && parsed_count < -kMaxSRandMemberNegativeCount) {
    return protocol::Response::Error(kOutOfRangeError);
  }

  return ReadTyped(engine, args[1], now_us, &cache::RedisObject::Set,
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
