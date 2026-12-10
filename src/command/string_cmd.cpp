#include "command/command_handlers.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "command/command_util.h"
#include "common/parse_utils.h"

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

std::optional<std::string> ComputeDeadline(std::string_view option,
                                           std::string_view amount_text,
                                           std::uint64_t now_us,
                                           std::uint64_t* deadline_us) {
  std::int64_t parsed = 0;
  if (!common::ParseInt64(amount_text, &parsed) || parsed <= 0) {
    return std::string(kInvalidExpireError);
  }
  const std::uint64_t amount = static_cast<std::uint64_t>(parsed);
  const std::uint64_t unit =
      (option == "EX" || option == "EXAT") ? kMicrosPerSecond : kMicrosPerMillisecond;
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  if (amount > kMax / unit) return std::string(kInvalidExpireError);
  const std::uint64_t scaled = amount * unit;
  if (option == "EX" || option == "PX") {
    if (scaled > kMax - now_us) return std::string(kInvalidExpireError);
    *deadline_us = now_us + scaled;
  } else {
    *deadline_us = scaled;
  }
  return std::nullopt;
}

std::optional<std::string> ParseSetOptions(CommandArgsView args,
                                           std::uint64_t now_us,
                                           SetOptions* options) {
  bool has_expiration = false;
  for (std::size_t i = 3; i < args.size(); ++i) {
    const std::string opt = common::ToUpperAscii(args[i]);
    if (opt == "NX" || opt == "XX") {
      if (options->nx || options->xx) return std::string(kSyntaxError);
      (opt == "NX" ? options->nx : options->xx) = true;
    } else if (opt == "GET") {
      if (options->get) return std::string(kSyntaxError);
      options->get = true;
    } else if (opt == "KEEPTTL") {
      if (has_expiration) return std::string(kSyntaxError);
      has_expiration = options->keep_ttl = true;
    } else if (opt == "EX" || opt == "PX" || opt == "EXAT" || opt == "PXAT") {
      if (has_expiration || i + 1 >= args.size()) return std::string(kSyntaxError);
      if (auto err = ComputeDeadline(opt, args[++i], now_us, &options->deadline_us)) {
        return err;
      }
      has_expiration = true;
    } else {
      return std::string(kSyntaxError);
    }
  }
  if (options->nx && options->get) return std::string(kSyntaxError);
  return std::nullopt;
}

protocol::Response ExecIntegerMutation(CommandArgsView args,
                                       cache::CacheEngine& engine,
                                       std::uint64_t now_us,
                                       std::int64_t operand, bool subtract) {
  const char* error = nullptr;
  std::int64_t next_value = 0;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::int64_t current = 0;
        std::uint64_t deadline_us = 0;
        if (existing != nullptr) {
          const cache::PackedString* str = existing->StringValue();
          if (existing->Type() != cache::RedisObjectType::kString || str == nullptr) {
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
        return {true,
                WithOptionalDeadline(
                    cache::RedisObject::MakeString(std::to_string(next_value)),
                    deadline_us)};
      },
      [&]() { return MakeRecord(args); }, now_us);

  return error ? protocol::Response::Error(error)
               : protocol::Response::Integer(next_value);
}

}  // namespace

protocol::Response ExecSet(CommandArgsView args, cache::CacheEngine& engine,
                           std::uint64_t now_us) {
  SetOptions options;
  if (auto error = ParseSetOptions(args, now_us, &options)) {
    return protocol::Response::Error(*error);
  }

  bool wrong_type = false;
  bool wrote = false;
  bool condition_failed = false;
  std::optional<std::string> old_value;

  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        const bool exists = existing != nullptr;
        if (options.get && exists) {
          const cache::PackedString* str = existing->StringValue();
          if (existing->Type() != cache::RedisObjectType::kString || str == nullptr) {
            wrong_type = true;
            return {false, std::nullopt};
          }
          old_value = str->ToString();
        }
        if ((options.nx && exists) || (options.xx && !exists)) {
          condition_failed = true;
          return {false, std::nullopt};
        }
        const std::uint64_t deadline =
            options.deadline_us != 0
                ? options.deadline_us
                : (options.keep_ttl && exists ? existing->DeadlineUs() : 0);
        wrote = true;
        return {true,
                WithOptionalDeadline(cache::RedisObject::MakeString(args[2]), deadline)};
      },
      [&]() { return MakeRecord("SET", args); }, now_us);

  if (wrong_type) return protocol::Response::Error(kWrongTypeError);
  if (options.get) {
    return (condition_failed || !old_value)
               ? protocol::Response::NullBulk()
               : protocol::Response::BulkString(std::move(*old_value));
  }
  return wrote ? protocol::Response::SimpleString("OK") : protocol::Response::NullBulk();
}

protocol::Response ExecGet(CommandArgsView args, cache::CacheEngine& engine,
                           std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kString>(
      engine, args[1], now_us, &cache::RedisObject::StringValue,
      [](const cache::PackedString* value) {
        return value ? protocol::Response::BulkString(value->View())
                     : protocol::Response::NullBulk();
      });
}

protocol::Response ExecMGet(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  std::vector<protocol::Response> elements;
  elements.reserve(args.size() - 1);
  for (std::size_t i = 1; i < args.size(); ++i) {
    const auto obj = engine.Get(args[i], now_us);
    const cache::PackedString* str =
        obj && obj->Type() == cache::RedisObjectType::kString ? obj->StringValue() : nullptr;
    elements.push_back(str ? protocol::Response::BulkString(str->View())
                           : protocol::Response::NullBulk());
  }
  return protocol::Response::Array(std::move(elements));
}

protocol::Response ExecSetNx(CommandArgsView args, cache::CacheEngine& engine,
                             std::uint64_t now_us) {
  bool set = false;
  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        if (existing != nullptr) return {false, std::nullopt};
        set = true;
        return {true, cache::RedisObject::MakeString(args[2])};
      },
      [&]() { return MakeRecord("SETNX", args); }, now_us);
  return protocol::Response::Integer(set ? 1 : 0);
}

protocol::Response ExecGetSet(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  bool wrong_type = false;
  std::optional<std::string> old_value;
  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        if (existing != nullptr) {
          const cache::PackedString* str = existing->StringValue();
          if (existing->Type() != cache::RedisObjectType::kString || str == nullptr) {
            wrong_type = true;
            return {false, std::nullopt};
          }
          old_value = str->ToString();
        }
        return {true, cache::RedisObject::MakeString(args[2])};
      },
      [&]() { return MakeRecord("GETSET", args); }, now_us);

  if (wrong_type) return protocol::Response::Error(kWrongTypeError);
  return old_value ? protocol::Response::BulkString(std::move(*old_value))
                   : protocol::Response::NullBulk();
}

protocol::Response ExecStrLen(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  return ReadTyped<cache::RedisObjectType::kString>(
      engine, args[1], now_us, &cache::RedisObject::StringValue,
      [](const cache::PackedString* value) {
        return protocol::Response::Integer(
            value ? static_cast<std::int64_t>(value->Size()) : 0);
      });
}

protocol::Response ExecAppend(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  bool wrong_type = false;
  std::int64_t length = 0;
  engine.MutateKey(
      args[1],
      [&](const cache::RedisObject* existing) -> cache::MutationResult {
        std::string next;
        std::uint64_t deadline_us = 0;
        if (existing != nullptr) {
          const cache::PackedString* str = existing->StringValue();
          if (existing->Type() != cache::RedisObjectType::kString || str == nullptr) {
            wrong_type = true;
            return {false, std::nullopt};
          }
          next.reserve(str->Size() + args[2].size());
          next.append(str->View());
          deadline_us = existing->DeadlineUs();
        }
        next.append(args[2]);
        length = static_cast<std::int64_t>(next.size());
        return {true,
                WithOptionalDeadline(cache::RedisObject::MakeString(next), deadline_us)};
      },
      [&]() { return MakeRecord("APPEND", args); }, now_us);

  return wrong_type ? protocol::Response::Error(kWrongTypeError)
                    : protocol::Response::Integer(length);
}

protocol::Response ExecIncr(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return ExecIntegerMutation(args, engine, now_us, 1, false);
}

protocol::Response ExecDecr(CommandArgsView args, cache::CacheEngine& engine,
                            std::uint64_t now_us) {
  return ExecIntegerMutation(args, engine, now_us, 1, true);
}

protocol::Response ExecIncrBy(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  std::int64_t delta = 0;
  if (!common::ParseInt64(args[2], &delta)) {
    return protocol::Response::Error(kIntegerError);
  }
  return ExecIntegerMutation(args, engine, now_us, delta, false);
}

protocol::Response ExecDecrBy(CommandArgsView args, cache::CacheEngine& engine,
                              std::uint64_t now_us) {
  std::int64_t amount = 0;
  if (!common::ParseInt64(args[2], &amount)) {
    return protocol::Response::Error(kIntegerError);
  }
  return ExecIntegerMutation(args, engine, now_us, amount, true);
}

}  // namespace command
