#include <algorithm>
#include <array>
#include <cstdint>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "command/command_handlers.h"
#include "command/command_util.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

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

}  // namespace

void ExecSAdd(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  std::int64_t added = 0;
  bool wrong_type = false;
  MutateCommandKey(
      engine, args, now_us, [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::uint64_t deadline_us = 0;
        const auto* current = CurrentOrEmpty(existing, &cache::RedisObject::Set, &deadline_us);
        if (current == nullptr) {
          wrong_type = true;
          return {false, std::nullopt};
        }
        if (args.size() == 3) {
          auto next = current->InsertView(args[2]);
          if (!next) return {false, std::nullopt};
          added = 1;
          return {true,
                  WithOptionalDeadline(cache::RedisObject::MakeSet(std::move(*next)), deadline_us)};
        }
        const std::size_t before = current->Size();
        auto next =
            current->InsertBatchViews(args.size() - 2, [&](std::size_t i) { return args[2 + i]; });
        added = static_cast<std::int64_t>(next.Size() - before);
        if (added == 0) return {false, std::nullopt};
        return {true,
                WithOptionalDeadline(cache::RedisObject::MakeSet(std::move(next)), deadline_us)};
      });

  if (wrong_type) {
    protocol::AppendErrorFast(kWrongTypeError, out);
  } else {
    protocol::AppendIntegerFast(added, out);
  }
}

void ExecSIsMember(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                   std::string* out) {
  CollectionContains(args, engine, now_us, &cache::RedisObject::Set, out);
}

void ExecSRem(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  EraseCollectionMembers(args, engine, now_us, &cache::RedisObject::Set,
                         &cache::RedisObject::MakeSet, out);
}

void ExecSCard(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out) {
  CollectionSize(args, engine, now_us, &cache::RedisObject::Set, out);
}

void ExecSMembers(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                  std::string* out) {
  VisitTyped(
      engine, args[1], now_us, &cache::RedisObject::Set, out, [out](const cache::SetValue* set) {
        if (set == nullptr) {
          protocol::AppendArrayHeaderFast(0, out);
          return;
        }
        protocol::AppendArrayHeaderFast(set->Size(), out);
        set->ForEachView([out](std::string_view m) { protocol::AppendBulkStringFast(m, out); });
      });
}

void ExecSMIsMember(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out) {
  VisitTyped(engine, args[1], now_us, &cache::RedisObject::Set, out,
             [&](const cache::SetValue* set) {
               protocol::AppendArrayHeaderFast(args.size() - 2, out);
               for (std::size_t i = 2; i < args.size(); ++i) {
                 protocol::AppendIntegerFast(set && set->ContainsAs(args[i]) ? 1 : 0, out);
               }
             });
}

void ExecSPop(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  const bool has_count = args.size() == 3;
  std::int64_t parsed_count = 1;
  if (has_count) {
    if (!common::ParseInt64(args[2], &parsed_count) || parsed_count < 0) {
      protocol::AppendErrorFast(kIntegerError, out);
      return;
    }
    if (parsed_count == 0) {
      VisitTyped(engine, args[1], now_us, &cache::RedisObject::Set, out,
                 [out](const cache::SetValue*) { protocol::AppendArrayHeaderFast(0, out); });
      return;
    }
  }

  bool wrong_type = false;
  bool emptied = false;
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
        if (next.Empty()) {
          emptied = true;
          return {true, std::nullopt};
        }
        return {true, WithOptionalDeadline(cache::RedisObject::MakeSet(std::move(next)),
                                           existing->DeadlineUs())};
      },
      [&](auto&& emit) {
        if (emptied) {
          const std::array<std::string_view, 2> del_views = {"DEL", args[1]};
          emit(del_views);
          return;
        }
        std::vector<std::string_view> srem_views;
        srem_views.reserve(picked.size() + 2);
        srem_views.emplace_back("SREM");
        srem_views.push_back(args[1]);
        for (const std::string& m : picked) srem_views.emplace_back(m);
        emit(srem_views);
      },
      now_us);

  if (wrong_type) {
    protocol::AppendErrorFast(kWrongTypeError, out);
    return;
  }
  if (!has_count) {
    if (picked.empty()) {
      protocol::AppendNullBulkFast(out);
    } else {
      protocol::AppendBulkStringFast(picked.front(), out);
    }
    return;
  }
  protocol::AppendArrayHeaderFast(picked.size(), out);
  for (const std::string& m : picked) protocol::AppendBulkStringFast(m, out);
}

void ExecSRandMember(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out) {
  const bool has_count = args.size() == 3;
  std::int64_t parsed_count = 1;
  if (has_count && !common::ParseInt64(args[2], &parsed_count)) {
    protocol::AppendErrorFast(kIntegerError, out);
    return;
  }
  if (has_count && parsed_count < -kMaxSRandMemberNegativeCount) {
    protocol::AppendErrorFast(kOutOfRangeError, out);
    return;
  }

  VisitTyped(engine, args[1], now_us, &cache::RedisObject::Set, out,
             [&](const cache::SetValue* set) {
               if (!set || set->Empty()) {
                 if (has_count) {
                   protocol::AppendArrayHeaderFast(0, out);
                 } else {
                   protocol::AppendNullBulkFast(out);
                 }
                 return;
               }
               auto views = CollectViews(*set);
               if (!has_count) {
                 std::uniform_int_distribution<std::size_t> dist(0, views.size() - 1);
                 protocol::AppendBulkStringFast(views[dist(RandomEngine())], out);
                 return;
               }
               if (parsed_count == 0) {
                 protocol::AppendArrayHeaderFast(0, out);
                 return;
               }
               if (parsed_count > 0) {
                 PickUniqueViews(views, static_cast<std::size_t>(parsed_count));
                 protocol::AppendArrayHeaderFast(views.size(), out);
                 for (std::string_view m : views) protocol::AppendBulkStringFast(m, out);
               } else {
                 const std::size_t count = static_cast<std::size_t>(-parsed_count);
                 protocol::AppendArrayHeaderFast(count, out);
                 std::uniform_int_distribution<std::size_t> dist(0, views.size() - 1);
                 auto& rng = RandomEngine();
                 for (std::size_t i = 0; i < count; ++i) {
                   protocol::AppendBulkStringFast(views[dist(rng)], out);
                 }
               }
             });
}

}  // namespace command
