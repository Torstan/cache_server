#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>

#include "command/command_handlers.h"
#include "command/command_util.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"

namespace command {
namespace {

constexpr const char* kInvalidExpireError = "ERR invalid expire time in set";
constexpr std::uint64_t kMicrosPerSecond = 1'000'000ULL;
constexpr std::uint64_t kMicrosPerMillisecond = 1'000ULL;

struct SetOptions {
  bool nx = false;
  bool xx = false;
  bool get = false;
  bool keep_ttl = false;
  std::uint64_t deadline_us = 0;
};

bool CheckedSubtractInt64(std::int64_t left, std::int64_t right, std::int64_t* out) {
  if ((right > 0 && left < std::numeric_limits<std::int64_t>::min() + right) ||
      (right < 0 && left > std::numeric_limits<std::int64_t>::max() + right)) {
    return false;
  }
  *out = left - right;
  return true;
}

const char* ComputeDeadline(bool seconds_unit, bool relative, std::string_view amount_text,
                            std::uint64_t now_us, std::uint64_t* deadline_us) {
  std::int64_t parsed = 0;
  if (!common::ParseInt64(amount_text, &parsed) || parsed <= 0) return kInvalidExpireError;
  const std::uint64_t amount = static_cast<std::uint64_t>(parsed);
  const std::uint64_t unit = seconds_unit ? kMicrosPerSecond : kMicrosPerMillisecond;
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  if (amount > kMax / unit) return kInvalidExpireError;
  const std::uint64_t scaled = amount * unit;
  if (relative) {
    if (scaled > kMax - now_us) return kInvalidExpireError;
    *deadline_us = now_us + scaled;
  } else {
    *deadline_us = scaled;
  }
  return nullptr;
}

const char* ParseSetOptions(CommandArgsView args, std::uint64_t now_us, SetOptions* options) {
  bool has_expiration = false;
  for (std::size_t i = 3; i < args.size(); ++i) {
    const std::string_view opt = args[i];
    if (common::EqualsIgnoreCaseAscii(opt, "NX")) {
      if (options->nx || options->xx) return kSyntaxError;
      options->nx = true;
    } else if (common::EqualsIgnoreCaseAscii(opt, "XX")) {
      if (options->nx || options->xx) return kSyntaxError;
      options->xx = true;
    } else if (common::EqualsIgnoreCaseAscii(opt, "GET")) {
      if (options->get) return kSyntaxError;
      options->get = true;
    } else if (common::EqualsIgnoreCaseAscii(opt, "KEEPTTL")) {
      if (has_expiration) return kSyntaxError;
      has_expiration = options->keep_ttl = true;
    } else if (common::EqualsIgnoreCaseAscii(opt, "EX") ||
               common::EqualsIgnoreCaseAscii(opt, "PX") ||
               common::EqualsIgnoreCaseAscii(opt, "EXAT") ||
               common::EqualsIgnoreCaseAscii(opt, "PXAT")) {
      if (has_expiration || i + 1 >= args.size()) return kSyntaxError;
      const bool seconds_unit = (opt[0] == 'E' || opt[0] == 'e');
      const bool relative = (opt.size() == 2);
      if (const char* err =
              ComputeDeadline(seconds_unit, relative, args[++i], now_us, &options->deadline_us)) {
        return err;
      }
      has_expiration = true;
    } else {
      return kSyntaxError;
    }
  }
  return (options->nx && options->get) ? kSyntaxError : nullptr;
}

void ExecIntegerMutation(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                         std::int64_t operand, bool subtract, std::string* out) {
  const char* error = nullptr;
  std::int64_t next_value = 0;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::int64_t current = 0;
        std::uint64_t deadline_us = 0;
        if (existing != nullptr) {
          const cache::PackedString* str = existing->StringValue();
          if (str == nullptr) {
            error = kWrongTypeError;
            return {false, std::nullopt};
          }
          if (!common::ParseInt64(str->View(), &current)) {
            error = kIntegerError;
            return {false, std::nullopt};
          }
          deadline_us = existing->DeadlineUs();
        }
        const bool ok = subtract ? CheckedSubtractInt64(current, operand, &next_value)
                                 : CheckedAddInt64(current, operand, &next_value);
        if (!ok) {
          error = kOverflowError;
          return {false, std::nullopt};
        }
        char buf[32];
        const std::string_view encoded = common::FormatInt64ToBuffer(next_value, buf, sizeof(buf));
        return {true, WithOptionalDeadline(cache::RedisObject::MakeString(encoded), deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  if (error != nullptr) {
    protocol::AppendErrorFast(error, out);
  } else {
    protocol::AppendIntegerFast(next_value, out);
  }
}

void ApplySet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              const SetOptions& options, bool integer_reply, std::string* out) {
  bool wrong_type = false;
  bool wrote = false;
  std::optional<std::string> old_value;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        const bool exists = existing != nullptr;
        if (options.get && exists) {
          const cache::PackedString* str = existing->StringValue();
          if (str == nullptr) {
            wrong_type = true;
            return {false, std::nullopt};
          }
          old_value = str->ToString();
        }
        if ((options.nx && exists) || (options.xx && !exists)) {
          return {false, std::nullopt};
        }
        const std::uint64_t deadline =
            options.deadline_us != 0 ? options.deadline_us
                                     : (options.keep_ttl && exists ? existing->DeadlineUs() : 0);
        wrote = true;
        return {true, WithOptionalDeadline(cache::RedisObject::MakeString(args[2]), deadline)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  if (wrong_type) {
    protocol::AppendErrorFast(kWrongTypeError, out);
  } else if (integer_reply) {
    protocol::AppendIntegerFast(wrote ? 1 : 0, out);
  } else if (options.get) {
    if (old_value) {
      protocol::AppendBulkStringFast(*old_value, out);
    } else {
      protocol::AppendNullBulkFast(out);
    }
  } else if (wrote) {
    protocol::AppendOkRun(1, out);
  } else {
    protocol::AppendNullBulkFast(out);
  }
}

}  // namespace

void ExecSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
             std::string* out) {
  if (args.size() == 3) {
    engine.SetPlainString(args[1], args[2], now_us);
    protocol::AppendOkRun(1, out);
    return;
  }
  SetOptions options;
  if (const char* error = ParseSetOptions(args, now_us, &options)) {
    protocol::AppendErrorFast(error, out);
    return;
  }
  ApplySet(args, engine, now_us, options, false, out);
}

void ExecGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
             std::string* out) {
  const auto st = engine.VisitString(
      args[1], now_us, [out](std::string_view val) { protocol::AppendBulkStringFast(val, out); });
  if (st == cache::StringLookupStatus::kNotFound) {
    protocol::AppendNullBulkFast(out);
  } else if (st == cache::StringLookupStatus::kWrongType) {
    protocol::AppendErrorFast(kWrongTypeError, out);
  }
}

void ExecMGet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  const std::size_t count = args.size() - 1;
  protocol::AppendArrayHeaderFast(count, out);
  engine.GetBatchVisit(args.data() + 1, count, now_us,
                       [out](std::size_t, cache::StringLookupStatus st, std::string_view val) {
                         if (st == cache::StringLookupStatus::kFound) {
                           protocol::AppendBulkStringFast(val, out);
                         } else {
                           protocol::AppendNullBulkFast(out);
                         }
                       });
}

void ExecSetNx(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
               std::string* out) {
  SetOptions options;
  options.nx = true;
  ApplySet(args, engine, now_us, options, true, out);
}

void ExecGetSet(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out) {
  SetOptions options;
  options.get = true;
  ApplySet(args, engine, now_us, options, false, out);
}

void ExecStrLen(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out) {
  std::int64_t len = 0;
  const auto st = engine.VisitString(
      args[1], now_us, [&](std::string_view val) { len = static_cast<std::int64_t>(val.size()); });
  if (st == cache::StringLookupStatus::kWrongType) {
    protocol::AppendErrorFast(kWrongTypeError, out);
  } else {
    protocol::AppendIntegerFast(len, out);
  }
}

void ExecAppend(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out) {
  bool wrong_type = false;
  std::int64_t length = 0;
  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::string next;
        std::uint64_t deadline_us = 0;
        if (existing != nullptr) {
          const cache::PackedString* str = existing->StringValue();
          if (str == nullptr) {
            wrong_type = true;
            return {false, std::nullopt};
          }
          next.reserve(str->Size() + args[2].size());
          next.append(str->View());
          deadline_us = existing->DeadlineUs();
        }
        next.append(args[2]);
        length = static_cast<std::int64_t>(next.size());
        return {true, WithOptionalDeadline(cache::RedisObject::MakeString(next), deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  if (wrong_type) {
    protocol::AppendErrorFast(kWrongTypeError, out);
  } else {
    protocol::AppendIntegerFast(length, out);
  }
}

void ExecIncr(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  ExecIntegerMutation(args, engine, now_us, 1, false, out);
}

void ExecDecr(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
              std::string* out) {
  ExecIntegerMutation(args, engine, now_us, 1, true, out);
}

void ExecIncrBy(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out) {
  std::int64_t delta = 0;
  if (!common::ParseInt64(args[2], &delta)) {
    protocol::AppendErrorFast(kIntegerError, out);
    return;
  }
  ExecIntegerMutation(args, engine, now_us, delta, false, out);
}

void ExecDecrBy(CommandArgsView args, cache::CacheEngine& engine, std::uint64_t now_us,
                std::string* out) {
  std::int64_t amount = 0;
  if (!common::ParseInt64(args[2], &amount)) {
    protocol::AppendErrorFast(kIntegerError, out);
    return;
  }
  ExecIntegerMutation(args, engine, now_us, amount, true, out);
}

}  // namespace command
