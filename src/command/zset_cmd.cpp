#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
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

constexpr const char* kInvalidFloatError = "ERR value is not a valid float";
constexpr const char* kInvalidIncrementError = "ERR increment would produce NaN or Infinity";
constexpr std::size_t kStackTopKLimit = 64;

struct ZEntryView {
  std::string_view member;
  double score = 0.0;
};

struct ScoreBound {
  double value = 0.0;
  bool inclusive = true;
};

struct LexBound {
  enum class Kind : std::uint8_t { kNegInf, kPosInf, kValue };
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

enum class RangeMode : std::uint8_t { kRank, kScore, kLex };

struct ZRangeOptions {
  RangeMode mode = RangeMode::kRank;
  bool rev = false;
  bool with_scores = false;
  bool has_limit = false;
  std::int64_t offset = 0;
  std::int64_t count = 0;
};

double NormalizeZero(double value) { return value == 0.0 ? 0.0 : value; }

bool ParseScore(std::string_view text, double* out) {
  double score = 0.0;
  if (!common::ParseRedisDouble(text, &score)) return false;
  *out = NormalizeZero(score);
  return true;
}

bool ParseScoreBound(std::string_view text, ScoreBound* bound) {
  bool inclusive = true;
  if (!text.empty() && text.front() == '(') {
    inclusive = false;
    text.remove_prefix(1);
  }
  double value = 0.0;
  if (!ParseScore(text, &value)) return false;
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

bool ByScore(const ZEntryView& a, const ZEntryView& b) noexcept {
  return a.score != b.score ? a.score < b.score : a.member < b.member;
}

bool ByScoreRev(const ZEntryView& a, const ZEntryView& b) noexcept {
  return a.score != b.score ? a.score > b.score : a.member > b.member;
}

bool ByMember(const ZEntryView& a, const ZEntryView& b) noexcept { return a.member < b.member; }

bool ByMemberRev(const ZEntryView& a, const ZEntryView& b) noexcept { return a.member > b.member; }

std::pair<std::size_t, std::size_t> ClampRankRange(std::size_t total, std::int64_t start,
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

std::pair<std::size_t, std::size_t> ClampLimitRange(std::size_t total, std::int64_t offset,
                                                    std::int64_t count) {
  const std::int64_t size = static_cast<std::int64_t>(total);
  if (offset < 0 || count == 0 || offset >= size) return {0, 0};
  const std::int64_t end = (count > 0 && count < size - offset) ? offset + count : size;
  if (end <= offset) return {0, 0};
  return {static_cast<std::size_t>(offset), static_cast<std::size_t>(end)};
}

const char* ParseZAddArgs(CommandArgsView args, ZAddOptions* options,
                          std::vector<ZAddInput>* inputs) {
  auto set_flag = [](bool& flag) {
    if (flag) return false;
    flag = true;
    return true;
  };
  std::size_t index = 2;
  for (; index < args.size(); ++index) {
    const std::string_view opt = args[index];
    bool ok = true;
    if (common::EqualsIgnoreCaseAscii(opt, "NX"))
      ok = set_flag(options->nx);
    else if (common::EqualsIgnoreCaseAscii(opt, "XX"))
      ok = set_flag(options->xx);
    else if (common::EqualsIgnoreCaseAscii(opt, "GT"))
      ok = set_flag(options->gt);
    else if (common::EqualsIgnoreCaseAscii(opt, "LT"))
      ok = set_flag(options->lt);
    else if (common::EqualsIgnoreCaseAscii(opt, "CH"))
      ok = set_flag(options->ch);
    else if (common::EqualsIgnoreCaseAscii(opt, "INCR"))
      ok = set_flag(options->incr);
    else
      break;
    if (!ok) return kSyntaxError;
  }

  if ((options->nx && (options->xx || options->gt || options->lt)) ||
      (options->gt && options->lt)) {
    return kSyntaxError;
  }
  const std::size_t remaining = args.size() - index;
  if (remaining < 2 || remaining % 2 != 0 || (options->incr && remaining != 2)) {
    return kSyntaxError;
  }
  inputs->clear();
  inputs->reserve(remaining / 2);
  for (; index < args.size(); index += 2) {
    double score = 0.0;
    if (!ParseScore(args[index], &score)) return kInvalidFloatError;
    inputs->push_back(ZAddInput{score, args[index + 1]});
  }
  return nullptr;
}

struct ZIncrOutcome {
  const char* error = nullptr;
  bool prevented = false;
  double result_score = 0.0;
};

ZIncrOutcome IncrementZSetMemberCore(CommandArgsView args, cache::CacheEngine& engine,
                                     std::uint64_t now_us, std::string_view key, double increment,
                                     std::string_view member, const ZAddOptions& options) {
  ZIncrOutcome out;
  engine.MutateKey(
      key,
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::uint64_t deadline_us = 0;
        const auto* current = CurrentOrEmpty(existing, &cache::RedisObject::ZSet, &deadline_us);
        if (current == nullptr) {
          out.error = kWrongTypeError;
          return {false, std::nullopt};
        }
        const double* found = current->FindAs(member);
        const bool exists = found != nullptr;
        if ((exists && options.nx) || (!exists && options.xx)) {
          out.prevented = true;
          return {false, std::nullopt};
        }
        const double old_score = exists ? *found : 0.0;
        const double next_score = NormalizeZero(old_score + increment);
        if (std::isnan(next_score)) {
          out.error = kInvalidIncrementError;
          return {false, std::nullopt};
        }
        if (exists && ((options.gt && !(next_score > old_score)) ||
                       (options.lt && !(next_score < old_score)))) {
          out.prevented = true;
          return {false, std::nullopt};
        }
        out.result_score = next_score;
        if (exists && next_score == old_score) return {false, std::nullopt};
        return {true, WithOptionalDeadline(
                          cache::RedisObject::MakeZSet(current->SetView(member, next_score)),
                          deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);
  return out;
}

bool ParseZRangeOptions(CommandArgsView args, ZRangeOptions* options) {
  for (std::size_t i = 4; i < args.size(); ++i) {
    const std::string_view opt = args[i];
    if (common::EqualsIgnoreCaseAscii(opt, "BYSCORE")) {
      if (options->mode != RangeMode::kRank) return false;
      options->mode = RangeMode::kScore;
    } else if (common::EqualsIgnoreCaseAscii(opt, "BYLEX")) {
      if (options->mode != RangeMode::kRank) return false;
      options->mode = RangeMode::kLex;
    } else if (common::EqualsIgnoreCaseAscii(opt, "REV")) {
      if (options->rev) return false;
      options->rev = true;
    } else if (common::EqualsIgnoreCaseAscii(opt, "WITHSCORES")) {
      if (options->with_scores) return false;
      options->with_scores = true;
    } else if (common::EqualsIgnoreCaseAscii(opt, "LIMIT")) {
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
  return !(options->has_limit && options->mode == RangeMode::kRank) &&
         !(options->with_scores && options->mode == RangeMode::kLex);
}

protocol::Response RankResponse(cache::CacheEngine& engine, std::uint64_t now_us,
                                std::string_view key, std::string_view member, bool reverse) {
  return ReadTyped(engine, key, now_us, &cache::RedisObject::ZSet,
                   [&](const cache::ZSetValue* zset) -> protocol::Response {
                     if (!zset) return protocol::Response::NullBulk();
                     const double* target = zset->FindAs(member);
                     if (!target) return protocol::Response::NullBulk();
                     const double score = *target;
                     if (zset->HasScoreIndex()) {
                       const auto rank = zset->ScoreIndex().Rank(score, member, reverse);
                       return rank ? protocol::Response::Integer(*rank)
                                   : protocol::Response::NullBulk();
                     }
                     std::int64_t rank = 0;
                     zset->ForEachView([&](std::string_view m, double s) {
                       const bool before = reverse ? (s > score || (s == score && m > member))
                                                   : (s < score || (s == score && m < member));
                       if (before) ++rank;
                     });
                     return protocol::Response::Integer(rank);
                   });
}

struct ZAddOutcome {
  const char* error = nullptr;
  bool is_incr = false;
  bool prevented = false;
  double incr_score = 0.0;
  std::int64_t reply_count = 0;
};

ZAddOutcome ExecZAddCore(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us) {
  // Fast zero-allocation path for plain single-member `ZADD key score member`.
  if (args.size() == 4) {
    double score = 0.0;
    if (ParseScore(args[2], &score)) {
      ZAddOutcome out;
      const std::string_view member = args[3];
      engine.MutateKey(
          args[1],
          [&](const cache::RedisObject* existing) -> cache::MutationResult {
            std::uint64_t deadline_us = 0;
            const auto* current = CurrentOrEmpty(existing, &cache::RedisObject::ZSet, &deadline_us);
            if (current == nullptr) {
              out.error = kWrongTypeError;
              return {false, std::nullopt};
            }
            const double* original = current->Empty() ? nullptr : current->FindAs(member);
            if (original == nullptr) {
              out.reply_count = 1;
            } else if (*original == score) {
              return {false, std::nullopt};
            }
            return {true, WithOptionalDeadline(
                              cache::RedisObject::MakeZSet(current->SetView(member, score)),
                              deadline_us)};
          },
          [&]() { return MakeRecord(args); }, now_us);
      return out;
    }
  }

  ZAddOptions options;
  std::vector<ZAddInput> inputs;
  if (const char* err = ParseZAddArgs(args, &options, &inputs)) {
    return ZAddOutcome{err};
  }
  if (options.incr) {
    const ZIncrOutcome inc = IncrementZSetMemberCore(args, engine, now_us, args[1], inputs[0].score,
                                                     inputs[0].member, options);
    return ZAddOutcome{inc.error, true, inc.prevented, inc.result_score, 0};
  }

  const auto by_member = [](const ZAddInput& a, const ZAddInput& b) { return a.member < b.member; };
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
        std::uint64_t deadline_us = 0;
        const auto* current = CurrentOrEmpty(existing, &cache::RedisObject::ZSet, &deadline_us);
        if (current == nullptr) {
          wrong_type = true;
          return {false, std::nullopt};
        }
        if (filter_existing) {
          if (!current->Empty()) {
            const auto missing_end =
                std::remove_if(inputs.begin(), inputs.end(),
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

          if (score == original) continue;
          if (inputs.size() == 1)
            single_next = current->SetView(member, *score);
          else
            updates.emplace_back(member, *score);
        }

        if (added_count == 0 && changed_count == 0) return {false, std::nullopt};
        cache::ZSetValue next =
            single_next
                ? std::move(*single_next)
                : (updates.size() == 1 ? current->SetView(updates[0].first, updates[0].second)
                                       : current->SetBatchViews(updates.size(), [&](std::size_t i) {
                                           return updates[i];
                                         }));
        return {true,
                WithOptionalDeadline(cache::RedisObject::MakeZSet(std::move(next)), deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  if (wrong_type) return ZAddOutcome{kWrongTypeError};
  return ZAddOutcome{nullptr, false, false, 0.0,
                     options.ch ? added_count + changed_count : added_count};
}

// Zero-allocation top-k collector on a bounded stack max-heap (k <= 64).
template <typename Filter, typename Comp>
std::size_t CollectTopK(const cache::ZSetValue& zset, std::size_t k, ZEntryView* heap,
                        Filter&& accept, Comp cmp) {
  std::size_t size = 0;
  zset.ForEachView([&](std::string_view m, double s) {
    if (!accept(m, s)) return;
    const ZEntryView entry{m, s};
    if (size < k) {
      heap[size++] = entry;
      if (size == k) std::make_heap(heap, heap + k, cmp);
    } else if (cmp(entry, heap[0])) {
      std::pop_heap(heap, heap + k, cmp);
      heap[k - 1] = entry;
      std::push_heap(heap, heap + k, cmp);
    }
  });
  if (size == k) {
    std::sort_heap(heap, heap + k, cmp);
  } else if (size > 1) {
    std::sort(heap, heap + size, cmp);
  }
  return size;
}

template <typename EmitSlice, typename EmitError>
void RunZRange(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               EmitSlice&& emit_slice, EmitError&& emit_error) {
  ZRangeOptions options;
  if (!ParseZRangeOptions(args, &options)) {
    emit_error(kSyntaxError);
    return;
  }

  std::int64_t rank_start = 0;
  std::int64_t rank_stop = 0;
  ScoreBound score_lower;
  ScoreBound score_upper;
  LexBound lex_lower;
  LexBound lex_upper;
  const std::string_view lower_arg = options.rev ? args[3] : args[2];
  const std::string_view upper_arg = options.rev ? args[2] : args[3];
  if (options.mode == RangeMode::kRank) {
    if (!common::ParseInt64(args[2], &rank_start) || !common::ParseInt64(args[3], &rank_stop)) {
      emit_error(kSyntaxError);
      return;
    }
  } else if (options.mode == RangeMode::kScore) {
    if (!ParseScoreBound(lower_arg, &score_lower) || !ParseScoreBound(upper_arg, &score_upper)) {
      emit_error(kInvalidFloatError);
      return;
    }
  } else if (!ParseLexBound(lower_arg, &lex_lower) || !ParseLexBound(upper_arg, &lex_upper)) {
    emit_error(kSyntaxError);
    return;
  }

  engine.VisitCollection(
      args[1], now_us, &cache::RedisObject::ZSet,
      [&](const cache::ZSetValue* zset, bool wrong_type) {
        if (wrong_type) {
          emit_error(kWrongTypeError);
          return;
        }
        if (zset == nullptr || zset->Empty()) {
          emit_slice(nullptr, 0, 0, options.with_scores);
          return;
        }

        if (options.mode == RangeMode::kRank) {
          const auto [begin, end] = ClampRankRange(zset->Size(), rank_start, rank_stop);
          if (begin >= end) {
            emit_slice(nullptr, 0, 0, options.with_scores);
            return;
          }
          if (zset->HasScoreIndex()) {
            const std::size_t count = end - begin;
            if (count <= kStackTopKLimit) {
              ZEntryView buf[kStackTopKLimit];
              std::size_t n = 0;
              zset->ScoreIndex().VisitByRank(
                  begin, end, options.rev,
                  [&](std::string_view m, double s) { buf[n++] = ZEntryView{m, s}; });
              emit_slice(buf, 0, n, options.with_scores);
              return;
            }
            std::vector<ZEntryView> buf;
            buf.reserve(count);
            zset->ScoreIndex().VisitByRank(
                begin, end, options.rev,
                [&](std::string_view m, double s) { buf.push_back(ZEntryView{m, s}); });
            emit_slice(buf.data(), 0, buf.size(), options.with_scores);
            return;
          }
          const auto cmp = options.rev ? ByScoreRev : ByScore;
          if (end <= kStackTopKLimit) {
            ZEntryView heap[kStackTopKLimit];
            const std::size_t n =
                CollectTopK(*zset, end, heap, [](std::string_view, double) { return true; }, cmp);
            emit_slice(heap, begin, std::min(end, n), options.with_scores);
            return;
          }
          std::vector<ZEntryView> entries;
          entries.reserve(zset->Size());
          zset->ForEachView([&](std::string_view m, double s) { entries.push_back({m, s}); });
          if (end < entries.size()) {
            std::partial_sort(entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(end),
                              entries.end(), cmp);
          } else {
            std::sort(entries.begin(), entries.end(), cmp);
          }
          emit_slice(entries.data(), begin, end, options.with_scores);
          return;
        }

        // BYSCORE or BYLEX
        if (options.has_limit && (options.offset < 0 || options.count == 0)) {
          emit_slice(nullptr, 0, 0, options.with_scores);
          return;
        }
        if (options.mode == RangeMode::kScore && zset->HasScoreIndex()) {
          const cache::ScoreBTree::ScoreBound lo{score_lower.value, score_lower.inclusive};
          const cache::ScoreBTree::ScoreBound hi{score_upper.value, score_upper.inclusive};
          const std::size_t skip = options.has_limit ? static_cast<std::size_t>(options.offset) : 0;
          const bool bounded = options.has_limit && options.count > 0;
          const std::size_t max_take = bounded ? static_cast<std::size_t>(options.count)
                                               : std::numeric_limits<std::size_t>::max();
          if (bounded && max_take <= kStackTopKLimit) {
            ZEntryView buf[kStackTopKLimit];
            std::size_t seen = 0;
            std::size_t n = 0;
            zset->ScoreIndex().VisitByScore(lo, hi, options.rev, [&](std::string_view m, double s) {
              if (seen++ < skip) return true;
              buf[n++] = ZEntryView{m, s};
              return n < max_take;
            });
            emit_slice(buf, 0, n, options.with_scores);
            return;
          }
          std::vector<ZEntryView> buf;
          std::size_t seen = 0;
          zset->ScoreIndex().VisitByScore(lo, hi, options.rev, [&](std::string_view m, double s) {
            if (seen++ < skip) return true;
            buf.push_back(ZEntryView{m, s});
            return buf.size() < max_take;
          });
          emit_slice(buf.data(), 0, buf.size(), options.with_scores);
          return;
        }
        const bool small_top_k =
            options.has_limit && options.count > 0 &&
            options.offset <= static_cast<std::int64_t>(kStackTopKLimit) &&
            options.count <= static_cast<std::int64_t>(kStackTopKLimit) - options.offset;
        const auto cmp = options.mode == RangeMode::kScore ? (options.rev ? ByScoreRev : ByScore)
                                                           : (options.rev ? ByMemberRev : ByMember);
        auto accept = [&](std::string_view m, double s) {
          return options.mode == RangeMode::kScore ? ScoreInRange(s, score_lower, score_upper)
                                                   : LexInRange(m, lex_lower, lex_upper);
        };

        if (small_top_k) {
          const std::size_t begin = static_cast<std::size_t>(options.offset);
          const std::size_t end = static_cast<std::size_t>(options.offset + options.count);
          ZEntryView heap[kStackTopKLimit];
          const std::size_t n = CollectTopK(*zset, end, heap, accept, cmp);
          emit_slice(heap, std::min(begin, n), std::min(end, n), options.with_scores);
          return;
        }

        std::vector<ZEntryView> entries;
        zset->ForEachView([&](std::string_view m, double s) {
          if (accept(m, s)) entries.push_back({m, s});
        });
        const auto [begin, end] =
            options.has_limit ? ClampLimitRange(entries.size(), options.offset, options.count)
                              : std::pair<std::size_t, std::size_t>{0, entries.size()};
        if (begin >= end) {
          emit_slice(nullptr, 0, 0, options.with_scores);
          return;
        }
        if (end < entries.size()) {
          std::partial_sort(entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(end),
                            entries.end(), cmp);
        } else {
          std::sort(entries.begin(), entries.end(), cmp);
        }
        emit_slice(entries.data(), begin, end, options.with_scores);
      });
}

}  // namespace

protocol::Response ExecZAdd(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  const ZAddOutcome out = ExecZAddCore(args, engine, now_us);
  if (out.error != nullptr) return protocol::Response::Error(out.error);
  if (out.is_incr) {
    return out.prevented ? protocol::Response::NullBulk()
                         : protocol::Response::BulkString(common::FormatDouble(out.incr_score));
  }
  return protocol::Response::Integer(out.reply_count);
}

void ExecZAddDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                    std::string* out) {
  const ZAddOutcome res = ExecZAddCore(args, engine, now_us);
  if (res.error != nullptr) {
    protocol::AppendErrorFast(res.error, out);
  } else if (res.is_incr) {
    if (res.prevented) {
      protocol::AppendNullBulkFast(out);
    } else {
      char buf[64];
      protocol::AppendBulkStringFast(common::FormatDoubleToBuffer(res.incr_score, buf, sizeof(buf)),
                                     out);
    }
  } else {
    protocol::AppendIntegerFast(res.reply_count, out);
  }
}

protocol::Response ExecZScore(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  return ReadTyped(engine, args[1], now_us, &cache::RedisObject::ZSet,
                   [&](const cache::ZSetValue* zset) {
                     const double* found = zset ? zset->FindAs(args[2]) : nullptr;
                     return found ? protocol::Response::BulkString(common::FormatDouble(*found))
                                  : protocol::Response::NullBulk();
                   });
}

void ExecZScoreDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                      std::string* out) {
  VisitTypedDirect(engine, args[1], now_us, &cache::RedisObject::ZSet, out,
                   [&](const cache::ZSetValue* zset) {
                     const double* found = zset ? zset->FindAs(args[2]) : nullptr;
                     if (found != nullptr) {
                       char buf[64];
                       protocol::AppendBulkStringFast(
                           common::FormatDoubleToBuffer(*found, buf, sizeof(buf)), out);
                     } else {
                       protocol::AppendNullBulkFast(out);
                     }
                   });
}

protocol::Response ExecZRem(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return EraseCollectionMembers(args, engine, now_us, &cache::RedisObject::ZSet,
                                &cache::RedisObject::MakeZSet);
}

protocol::Response ExecZCard(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  return CollectionSize(args, engine, now_us, &cache::RedisObject::ZSet);
}

void ExecZCardDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                     std::string* out) {
  CollectionSizeDirect(args, engine, now_us, &cache::RedisObject::ZSet, out);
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
  ScoreBound lower;
  ScoreBound upper;
  if (!ParseScoreBound(args[2], &lower) || !ParseScoreBound(args[3], &upper)) {
    return protocol::Response::Error(kInvalidFloatError);
  }
  return ReadTyped(engine, args[1], now_us, &cache::RedisObject::ZSet,
                   [&](const cache::ZSetValue* zset) {
                     std::int64_t count = 0;
                     if (zset) {
                       if (zset->HasScoreIndex()) {
                         count = zset->ScoreIndex().CountByScore({lower.value, lower.inclusive},
                                                                 {upper.value, upper.inclusive});
                       } else {
                         zset->ForEachView([&](std::string_view, double score) {
                           if (ScoreInRange(score, lower, upper)) ++count;
                         });
                       }
                     }
                     return protocol::Response::Integer(count);
                   });
}

protocol::Response ExecZIncrBy(CommandArgsView args, cache::CacheEngine& engine,
                               std::uint64_t now_us) {
  double increment = 0.0;
  if (!ParseScore(args[2], &increment)) {
    return protocol::Response::Error(kInvalidFloatError);
  }
  const ZIncrOutcome out =
      IncrementZSetMemberCore(args, engine, now_us, args[1], increment, args[3], ZAddOptions{});
  if (out.error != nullptr) return protocol::Response::Error(out.error);
  if (out.prevented) return protocol::Response::NullBulk();
  return protocol::Response::BulkString(common::FormatDouble(out.result_score));
}

void ExecZIncrByDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                       std::string* out) {
  double increment = 0.0;
  if (!ParseScore(args[2], &increment)) {
    protocol::AppendErrorFast(kInvalidFloatError, out);
    return;
  }
  const ZIncrOutcome res =
      IncrementZSetMemberCore(args, engine, now_us, args[1], increment, args[3], ZAddOptions{});
  if (res.error != nullptr) {
    protocol::AppendErrorFast(res.error, out);
  } else if (res.prevented) {
    protocol::AppendNullBulkFast(out);
  } else {
    char buf[64];
    protocol::AppendBulkStringFast(common::FormatDoubleToBuffer(res.result_score, buf, sizeof(buf)),
                                   out);
  }
}

protocol::Response ExecZRange(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  protocol::Response response;
  RunZRange(
      args, engine, now_us,
      [&](const ZEntryView* entries, std::size_t begin, std::size_t end, bool with_scores) {
        std::vector<protocol::Response> elements;
        elements.reserve((end - begin) * (with_scores ? 2 : 1));
        for (std::size_t i = begin; i < end; ++i) {
          elements.push_back(protocol::Response::BulkString(entries[i].member));
          if (with_scores) {
            elements.push_back(
                protocol::Response::BulkString(common::FormatDouble(entries[i].score)));
          }
        }
        response = protocol::Response::Array(std::move(elements));
      },
      [&](const char* err) { response = protocol::Response::Error(err); });
  return response;
}

void ExecZRangeDirect(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                      std::string* out) {
  RunZRange(
      args, engine, now_us,
      [out](const ZEntryView* entries, std::size_t begin, std::size_t end, bool with_scores) {
        const std::size_t count = end > begin ? (end - begin) : 0;
        protocol::AppendArrayHeaderFast(count * (with_scores ? 2 : 1), out);
        char score_buf[64];
        for (std::size_t i = begin; i < end; ++i) {
          protocol::AppendBulkStringFast(entries[i].member, out);
          if (with_scores) {
            protocol::AppendBulkStringFast(
                common::FormatDoubleToBuffer(entries[i].score, score_buf, sizeof(score_buf)), out);
          }
        }
      },
      [out](const char* err) { protocol::AppendErrorFast(err, out); });
}

}  // namespace command
