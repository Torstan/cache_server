#include "command/command_handlers.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "command/command_util.h"
#include "common/parse_utils.h"

namespace command {
namespace {

constexpr const char* kInvalidFloatError = "ERR value is not a valid float";
constexpr const char* kInvalidIncrementError =
    "ERR increment would produce NaN or Infinity";

struct ZEntryView {
  std::string_view member;
  double score = 0.0;
};

struct ScoreBound {
  double value = 0.0;
  bool inclusive = true;
};

struct LexBound {
  enum class Kind { kNegInf, kPosInf, kValue };
  Kind kind = Kind::kValue;
  std::string_view value;
  bool inclusive = true;
};

struct ZAddOptions {
  bool nx = false;
  bool xx = false;
  bool gt = false;
  bool lt = false;
  bool ch = false;
  bool incr = false;
};

struct ZAddInput {
  double score = 0.0;
  std::string_view member;
};

enum class ZAddParseStatus { kOk, kSyntax, kInvalidFloat };
enum class RangeMode { kRank, kScore, kLex };

struct ZRangeOptions {
  RangeMode mode = RangeMode::kRank;
  bool rev = false;
  bool with_scores = false;
  bool has_limit = false;
  std::int64_t offset = 0;
  std::int64_t count = 0;
};

double NormalizeZero(double value) { return value == 0.0 ? 0.0 : value; }

bool ParseFiniteScore(std::string_view text, double* out) {
  double score = 0.0;
  if (!common::ParseFiniteDouble(text, &score)) return false;
  *out = NormalizeZero(score);
  return true;
}

bool ParseScoreBound(std::string_view text, ScoreBound* bound) {
  bool inclusive = true;
  if (!text.empty() && text.front() == '(') {
    inclusive = false;
    text.remove_prefix(1);
  }
  if (text.empty()) return false;
  const std::string upper = common::ToUpperAscii(text);
  double value = 0.0;
  if (upper == "+INF" || upper == "INF" || upper == "+INFINITY" || upper == "INFINITY") {
    value = std::numeric_limits<double>::infinity();
  } else if (upper == "-INF" || upper == "-INFINITY") {
    value = -std::numeric_limits<double>::infinity();
  } else if (!ParseFiniteScore(text, &value)) {
    return false;
  }
  *bound = ScoreBound{value, inclusive};
  return true;
}

bool ScoreInRange(double score, const ScoreBound& lower, const ScoreBound& upper) {
  return (lower.inclusive ? score >= lower.value : score > lower.value) &&
         (upper.inclusive ? score <= upper.value : score < upper.value);
}

bool ParseLexBound(std::string_view text, LexBound* bound) {
  if (text == "-") {
    *bound = {LexBound::Kind::kNegInf, {}, true};
    return true;
  }
  if (text == "+") {
    *bound = {LexBound::Kind::kPosInf, {}, true};
    return true;
  }
  if (!text.empty() && (text.front() == '[' || text.front() == '(')) {
    const bool inclusive = text.front() == '[';
    text.remove_prefix(1);
    *bound = {LexBound::Kind::kValue, text, inclusive};
    return true;
  }
  return false;
}

bool LexInRange(std::string_view member, const LexBound& lower, const LexBound& upper) {
  if (lower.kind == LexBound::Kind::kPosInf || upper.kind == LexBound::Kind::kNegInf) {
    return false;
  }
  if (lower.kind == LexBound::Kind::kValue) {
    const int cmp = member.compare(lower.value);
    if (lower.inclusive ? cmp < 0 : cmp <= 0) return false;
  }
  if (upper.kind == LexBound::Kind::kValue) {
    const int cmp = member.compare(upper.value);
    if (upper.inclusive ? cmp > 0 : cmp >= 0) return false;
  }
  return true;
}

bool ByScore(const ZEntryView& a, const ZEntryView& b) {
  return a.score != b.score ? a.score < b.score : a.member < b.member;
}

std::pair<std::size_t, std::size_t> ClampRankRange(std::size_t total,
                                                   std::int64_t start,
                                                   std::int64_t stop) {
  const std::int64_t size = static_cast<std::int64_t>(total);
  if (size == 0) return {0, 0};
  if (start < 0) start += size;
  if (stop < 0) stop += size;
  if (start < 0) start = 0;
  if (stop < 0 || start >= size) return {0, 0};
  if (stop >= size) stop = size - 1;
  if (start > stop) return {0, 0};
  return {static_cast<std::size_t>(start), static_cast<std::size_t>(stop + 1)};
}

std::pair<std::size_t, std::size_t> ClampLimitRange(std::size_t total,
                                                    std::int64_t offset,
                                                    std::int64_t count) {
  const std::int64_t size = static_cast<std::int64_t>(total);
  if (offset < 0 || count == 0 || offset >= size) return {0, 0};
  const std::int64_t end =
      (count > 0 && count < size - offset) ? offset + count : size;
  if (end <= offset) return {0, 0};
  return {static_cast<std::size_t>(offset), static_cast<std::size_t>(end)};
}

protocol::Response SliceToResponse(const std::vector<ZEntryView>& entries,
                                   std::size_t begin, std::size_t end,
                                   bool with_scores) {
  std::vector<protocol::Response> elements;
  elements.reserve((end - begin) * (with_scores ? 2 : 1));
  for (std::size_t i = begin; i < end; ++i) {
    elements.push_back(protocol::Response::BulkString(entries[i].member));
    if (with_scores) {
      elements.push_back(
          protocol::Response::BulkString(common::FormatDouble(entries[i].score)));
    }
  }
  return protocol::Response::Array(std::move(elements));
}

ZAddParseStatus ParseZAddArgs(CommandArgsView args, ZAddOptions* options,
                              std::vector<ZAddInput>* inputs) {
  auto set_flag = [](bool& flag) {
    if (flag) return false;
    flag = true;
    return true;
  };
  std::size_t index = 2;
  for (; index < args.size(); ++index) {
    const std::string opt = common::ToUpperAscii(args[index]);
    bool ok = true;
    if (opt == "NX") ok = set_flag(options->nx);
    else if (opt == "XX") ok = set_flag(options->xx);
    else if (opt == "GT") ok = set_flag(options->gt);
    else if (opt == "LT") ok = set_flag(options->lt);
    else if (opt == "CH") ok = set_flag(options->ch);
    else if (opt == "INCR") ok = set_flag(options->incr);
    else break;
    if (!ok) return ZAddParseStatus::kSyntax;
  }

  if ((options->nx && (options->xx || options->gt || options->lt)) ||
      (options->gt && options->lt)) {
    return ZAddParseStatus::kSyntax;
  }
  const std::size_t remaining = args.size() - index;
  if (remaining < 2 || remaining % 2 != 0 || (options->incr && remaining != 2)) {
    return ZAddParseStatus::kSyntax;
  }
  inputs->clear();
  inputs->reserve(remaining / 2);
  for (; index < args.size(); index += 2) {
    double score = 0.0;
    if (!ParseFiniteScore(args[index], &score)) return ZAddParseStatus::kInvalidFloat;
    inputs->push_back(ZAddInput{score, args[index + 1]});
  }
  return ZAddParseStatus::kOk;
}

protocol::Response IncrementZSetMember(CommandArgsView args,
                                       cache::CacheEngine& engine,
                                       std::uint64_t now_us, std::string_view key,
                                       double increment, std::string_view member,
                                       const ZAddOptions& options) {
  const char* error = nullptr;
  bool prevented = false;
  double result_score = 0.0;

  engine.MutateKey(
      key,
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        static const cache::ZSetValue kEmptyZSet;
        const cache::ZSetValue* current = &kEmptyZSet;
        std::uint64_t deadline_us = 0;
        if (existing != nullptr) {
          current = existing->ZSet();
          if (existing->Type() != cache::RedisObjectType::kZSet || current == nullptr) {
            error = kWrongTypeError;
            return {false, std::nullopt};
          }
          deadline_us = existing->DeadlineUs();
        }
        const double* found = current->FindAs(member);
        const bool exists = found != nullptr;
        if ((exists && options.nx) || (!exists && options.xx)) {
          prevented = true;
          return {false, std::nullopt};
        }
        const double old_score = exists ? *found : 0.0;
        const double next_score = NormalizeZero(old_score + increment);
        if (!std::isfinite(next_score)) {
          error = kInvalidIncrementError;
          return {false, std::nullopt};
        }
        if (exists && ((options.gt && !(next_score > old_score)) ||
                       (options.lt && !(next_score < old_score)))) {
          prevented = true;
          return {false, std::nullopt};
        }
        result_score = next_score;
        if (exists && next_score == old_score) return {false, std::nullopt};
        return {true,
                WithOptionalDeadline(
                    cache::RedisObject::MakeZSet(current->SetView(member, next_score)),
                    deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  if (error) return protocol::Response::Error(error);
  if (prevented) return protocol::Response::NullBulk();
  return protocol::Response::BulkString(common::FormatDouble(result_score));
}

bool ParseZRangeOptions(CommandArgsView args, ZRangeOptions* options) {
  for (std::size_t i = 4; i < args.size(); ++i) {
    const std::string opt = common::ToUpperAscii(args[i]);
    if (opt == "BYSCORE" || opt == "BYLEX") {
      if (options->mode != RangeMode::kRank) return false;
      options->mode = opt == "BYSCORE" ? RangeMode::kScore : RangeMode::kLex;
    } else if (opt == "REV") {
      if (options->rev) return false;
      options->rev = true;
    } else if (opt == "WITHSCORES") {
      if (options->with_scores) return false;
      options->with_scores = true;
    } else if (opt == "LIMIT") {
      if (options->has_limit || i + 2 >= args.size() ||
          !common::ParseInt64(args[i + 1], &options->offset) ||
          !common::ParseInt64(args[i + 2], &options->count)) {
        return false;
      }
      options->has_limit = true;
      i += 2;
    } else {
      return false;
    }
  }
  return !(options->has_limit && options->mode == RangeMode::kRank);
}

protocol::Response RankResponse(cache::CacheEngine& engine, std::uint64_t now_us,
                                std::string_view key, std::string_view member,
                                bool reverse) {
  return ReadTyped<cache::RedisObjectType::kZSet>(
      engine, key, now_us, &cache::RedisObject::ZSet,
      [&](const cache::ZSetValue* zset) -> protocol::Response {
        if (!zset) return protocol::Response::NullBulk();
        const double* target = zset->FindAs(member);
        if (!target) return protocol::Response::NullBulk();
        const double score = *target;
        std::int64_t rank = 0;
        zset->ForEachView([&](std::string_view m, double s) {
          const bool before = reverse ? (s > score || (s == score && m > member))
                                      : (s < score || (s == score && m < member));
          if (before) ++rank;
        });
        return protocol::Response::Integer(rank);
      });
}

}  // namespace

protocol::Response ExecZAdd(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  ZAddOptions options;
  std::vector<ZAddInput> inputs;
  const ZAddParseStatus status = ParseZAddArgs(args, &options, &inputs);
  if (status == ZAddParseStatus::kSyntax) return protocol::Response::Error(kSyntaxError);
  if (status == ZAddParseStatus::kInvalidFloat) {
    return protocol::Response::Error(kInvalidFloatError);
  }
  if (options.incr) {
    return IncrementZSetMember(args, engine, now_us, args[1], inputs[0].score,
                               inputs[0].member, options);
  }

  // Different members are independent. Keep each member's updates in request order.
  const auto by_member = [](const ZAddInput& a, const ZAddInput& b) {
    return a.member < b.member;
  };
  const bool needs_sort = !std::is_sorted(inputs.begin(), inputs.end(), by_member);
  const bool filter_existing = options.nx && needs_sort;
  if (needs_sort && !options.nx) {
    std::stable_sort(inputs.begin(), inputs.end(), by_member);
  }

  std::int64_t added_count = 0;
  std::int64_t changed_count = 0;
  bool wrong_type = false;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        static const cache::ZSetValue kEmptyZSet;
        const cache::ZSetValue* current = &kEmptyZSet;
        std::uint64_t deadline_us = 0;
        if (existing != nullptr) {
          current = existing->ZSet();
          if (existing->Type() != cache::RedisObjectType::kZSet || current == nullptr) {
            wrong_type = true;
            return {false, std::nullopt};
          }
          deadline_us = existing->DeadlineUs();
        }
        if (filter_existing) {
          if (!current->Empty()) {
            // An NX retry can reject the whole batch before sorting.
            const auto missing_end = std::remove_if(
                inputs.begin(), inputs.end(),
                [&](const ZAddInput& in) { return current->ContainsAs(in.member); });
            if (missing_end == inputs.begin()) return {false, std::nullopt};
            inputs.erase(missing_end, inputs.end());
          }
          std::stable_sort(inputs.begin(), inputs.end(), by_member);
        }

        std::vector<std::pair<std::string_view, double>> updates;
        std::optional<cache::ZSetValue> single_next;
        for (std::size_t i = 0; i < inputs.size();) {
          const std::string_view member = inputs[i].member;
          const double* original =
              (filter_existing || current->Empty()) ? nullptr : current->FindAs(member);
          const double* score = original;
          do {
            const double& next = inputs[i++].score;
            if (!score) {
              if (options.xx) continue;
              ++added_count;
            } else {
              if (options.nx || next == *score || (options.gt && next < *score) ||
                  (options.lt && next > *score)) {
                continue;
              }
              ++changed_count;
            }
            score = &next;
          } while (i < inputs.size() && inputs[i].member == member);

          // An accepted input still counts if a later one restores the old score.
          if (score == original) continue;
          if (inputs.size() == 1) single_next = current->SetView(member, *score);
          else updates.emplace_back(member, *score);
        }

        if (added_count == 0 && changed_count == 0) return {false, std::nullopt};
        cache::ZSetValue next =
            single_next
                ? std::move(*single_next)
                : (updates.size() == 1
                       ? current->SetView(updates[0].first, updates[0].second)
                       : (updates.empty()
                              ? *current
                              : current->SetBatchViews(
                                    updates.size(),
                                    [&](std::size_t i) { return updates[i]; })));
        return {true,
                WithOptionalDeadline(cache::RedisObject::MakeZSet(std::move(next)),
                                     deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  if (wrong_type) return protocol::Response::Error(kWrongTypeError);
  return protocol::Response::Integer(options.ch ? added_count + changed_count
                                                : added_count);
}

protocol::Response ExecZScore(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kZSet>(
      engine, args[1], now_us, &cache::RedisObject::ZSet,
      [&](const cache::ZSetValue* zset) {
        const double* found = zset ? zset->FindAs(args[2]) : nullptr;
        return found ? protocol::Response::BulkString(common::FormatDouble(*found))
                     : protocol::Response::NullBulk();
      });
}

protocol::Response ExecZRem(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return EraseCollectionMembers<cache::RedisObjectType::kZSet>(
      args, engine, now_us, "ZREM", &cache::RedisObject::ZSet,
      &cache::RedisObject::MakeZSet);
}

protocol::Response ExecZCard(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kZSet>(
      engine, args[1], now_us, &cache::RedisObject::ZSet,
      [](const cache::ZSetValue* zset) {
        return protocol::Response::Integer(
            zset ? static_cast<std::int64_t>(zset->Size()) : 0);
      });
}

protocol::Response ExecZRank(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return RankResponse(engine, now_us, args[1], args[2], false);
}

protocol::Response ExecZRevRank(CommandArgsView args, cache::CacheEngine& engine,
                                std::uint64_t now_us) {
  return RankResponse(engine, now_us, args[1], args[2], true);
}

protocol::Response ExecZCount(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  ScoreBound lower, upper;
  if (!ParseScoreBound(args[2], &lower) || !ParseScoreBound(args[3], &upper)) {
    return protocol::Response::Error(kInvalidFloatError);
  }
  return ReadTyped<cache::RedisObjectType::kZSet>(
      engine, args[1], now_us, &cache::RedisObject::ZSet,
      [&](const cache::ZSetValue* zset) {
        std::int64_t count = 0;
        if (zset) {
          zset->ForEachView([&](std::string_view, double score) {
            if (ScoreInRange(score, lower, upper)) ++count;
          });
        }
        return protocol::Response::Integer(count);
      });
}

protocol::Response ExecZIncrBy(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  double increment = 0.0;
  if (!ParseFiniteScore(args[2], &increment)) {
    return protocol::Response::Error(kInvalidFloatError);
  }
  return IncrementZSetMember(args, engine, now_us, args[1], increment, args[3],
                             ZAddOptions{});
}

protocol::Response ExecZRange(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  ZRangeOptions options;
  if (!ParseZRangeOptions(args, &options)) {
    return protocol::Response::Error(kSyntaxError);
  }

  std::int64_t rank_start = 0, rank_stop = 0;
  ScoreBound score_lower, score_upper;
  LexBound lex_lower, lex_upper;
  const std::string_view lower_arg = options.rev ? args[3] : args[2];
  const std::string_view upper_arg = options.rev ? args[2] : args[3];
  if (options.mode == RangeMode::kRank) {
    if (!common::ParseInt64(args[2], &rank_start) ||
        !common::ParseInt64(args[3], &rank_stop)) {
      return protocol::Response::Error(kSyntaxError);
    }
  } else if (options.mode == RangeMode::kScore) {
    if (!ParseScoreBound(lower_arg, &score_lower) ||
        !ParseScoreBound(upper_arg, &score_upper)) {
      return protocol::Response::Error(kInvalidFloatError);
    }
  } else if (!ParseLexBound(lower_arg, &lex_lower) ||
             !ParseLexBound(upper_arg, &lex_upper)) {
    return protocol::Response::Error(kSyntaxError);
  }

  return ReadTyped<cache::RedisObjectType::kZSet>(
      engine, args[1], now_us, &cache::RedisObject::ZSet,
      [&](const cache::ZSetValue* zset) -> protocol::Response {
        if (!zset) return protocol::Response::Array({});
        std::vector<ZEntryView> entries;
        if (options.mode == RangeMode::kRank) {
          entries.reserve(zset->Size());
          zset->ForEachView(
              [&](std::string_view m, double s) { entries.push_back({m, s}); });
          std::sort(entries.begin(), entries.end(), ByScore);
          if (options.rev) std::reverse(entries.begin(), entries.end());
          const auto [begin, end] =
              ClampRankRange(entries.size(), rank_start, rank_stop);
          return SliceToResponse(entries, begin, end, options.with_scores);
        }

        if (options.mode == RangeMode::kScore) {
          zset->ForEachView([&](std::string_view m, double s) {
            if (ScoreInRange(s, score_lower, score_upper)) entries.push_back({m, s});
          });
          std::sort(entries.begin(), entries.end(), ByScore);
        } else {
          zset->ForEachView([&](std::string_view m, double s) {
            if (LexInRange(m, lex_lower, lex_upper)) entries.push_back({m, s});
          });
          std::sort(entries.begin(), entries.end(),
                    [](const ZEntryView& a, const ZEntryView& b) {
                      return a.member < b.member;
                    });
        }
        if (options.rev) std::reverse(entries.begin(), entries.end());
        const auto [begin, end] =
            options.has_limit
                ? ClampLimitRange(entries.size(), options.offset, options.count)
                : std::pair<std::size_t, std::size_t>{0, entries.size()};
        return SliceToResponse(entries, begin, end, options.with_scores);
      });
}

}  // namespace command
