#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "cache/cache_engine.h"
#include "command/command_dispatcher.h"
#include "common/glob_match.h"
#include "common/parse_utils.h"
#include "protocol/resp_codec.h"
#include "repl/repl_frame.h"
#include "repl/snapshot_codec.h"
#include "resp_test_utils.h"

namespace {

[[noreturn]] void FailContract(const char* msg) {
  (void)msg;
  std::abort();
}

void FuzzRespCodec(const uint8_t* data, size_t size) {
  if (size < 4) return;
  const size_t max_stream = 16U + (data[0] % 240U);
  const size_t max_bulk = (data[1] == 0) ? 0U : (data[1] % 64U);
  const size_t max_arr = data[2] % 24U;
  const size_t chunk = 1U + (data[3] % 9U);
  const std::string_view wire(reinterpret_cast<const char*>(data + 4), size - 4);
  const auto accept = [](std::string_view name, size_t count) {
    return count <= 8 || name == "CACHE.REPL";
  };

  protocol::RespCodec fast_codec(max_stream, max_bulk, max_arr);
  protocol::RespCodec gen_codec(max_stream, max_bulk, max_arr);

  size_t off = 0;
  while (off < wire.size()) {
    const size_t step = std::min(chunk, wire.size() - off);
    const std::string_view piece = wire.substr(off, step);

    // Feed fast_codec via zero-copy PrepareReadBuffer/CommitReadBytes.
    bool fast_app = true;
    size_t sub = 0;
    while (sub < piece.size()) {
      char* ptr = nullptr;
      size_t cap = 0;
      if (!fast_codec.PrepareReadBuffer(piece.size() - sub, &ptr, &cap)) {
        fast_app = false;
        break;
      }
      const size_t take = std::min(cap, piece.size() - sub);
      std::memcpy(ptr, piece.data() + sub, take);
      fast_codec.CommitReadBytes(take);
      sub += take;
    }
    const bool gen_app = gen_codec.AppendBytes(piece);
    if (fast_app != gen_app) FailContract("PrepareReadBuffer vs AppendBytes limit mismatch");
    if (!fast_app) break;

    if (fast_codec.BufferedBytes() > max_stream || gen_codec.BufferedBytes() > max_stream) {
      FailContract("BufferedBytes exceeded max_stream_bytes");
    }

    // Drain commands on both paths and verify black-box equivalence.
    while (true) {
      const auto fast = fast_codec.TryNextFastCommand();
      bool fast_ok = false;
      bool used_fast = false;
      std::vector<std::string> fast_args;
      if (fast.kind == protocol::FastCommandKind::kGet) {
        fast_ok = true;
        used_fast = true;
        fast_args = {"GET", std::string(fast.key)};
      } else if (fast.kind == protocol::FastCommandKind::kSet) {
        fast_ok = true;
        used_fast = true;
        fast_args = {"SET", std::string(fast.key), std::string(fast.value)};
      } else {
        if (fast_codec.HasProtocolError()) FailContract("TryNextFastCommand set protocol error");
        std::vector<std::string_view> views;
        fast_ok = fast_codec.NextCommandViews(&views, accept);
        for (auto v : views) fast_args.emplace_back(v);
      }

      std::vector<std::string_view> gen_views;
      const bool gen_ok = gen_codec.NextCommandViews(&gen_views, accept);
      if (fast_ok != gen_ok || fast_codec.HasProtocolError() != gen_codec.HasProtocolError()) {
        FailContract("Fast vs generic RespCodec parse/error divergence");
      }
      if (!fast_ok) break;
      if (fast_args.size() != gen_views.size()) FailContract("Arity divergence");
      for (size_t i = 0; i < gen_views.size(); ++i) {
        const bool eq = (used_fast && i == 0) ? (common::ToUpperAscii(gen_views[0]) == fast_args[0])
                                              : (gen_views[i] == fast_args[i]);
        if (!eq) FailContract("Argument payload divergence");
      }
    }
    fast_codec.Compact();
    gen_codec.Compact();
    if (fast_codec.BufferedBytes() != gen_codec.BufferedBytes()) {
      FailContract("BufferedBytes diverged after Compact");
    }
    off += step;
  }
}

void FuzzWireDecoders(const uint8_t* data, size_t size) {
  const std::string_view wire(reinterpret_cast<const char*>(data), size);
  if (const auto frame = repl::DecodeFrame(wire); frame.has_value()) {
    const std::string re = repl::EncodeFrame(*frame);
    const auto frame2 = repl::DecodeFrame(re);
    if (!frame2.has_value() || frame2->subcmd != frame->subcmd ||
        frame2->session_id != frame->session_id || frame2->slot_id != frame->slot_id ||
        frame2->base_seq != frame->base_seq) {
      FailContract("DecodeFrame -> EncodeFrame -> DecodeFrame round-trip mismatch");
    }
  }
  if (const auto snap = repl::DecodeSnapshotPayload(wire); snap.has_value()) {
    const std::string re = repl::EncodeSnapshotPayload(*snap);
    const auto snap2 = repl::DecodeSnapshotPayload(re);
    if (!snap2.has_value() || snap2->Size() != snap->Size()) {
      FailContract("DecodeSnapshotPayload round-trip size mismatch");
    }
  }
}

void FuzzGlobMatch(const uint8_t* data, size_t size) {
  if (size < 2) return;
  const size_t split = data[0] % size;
  const std::string_view pat(reinterpret_cast<const char*>(data + 1), std::min(split, size - 1));
  const std::string_view txt(reinterpret_cast<const char*>(data + 1 + pat.size()),
                             size - 1 - pat.size());
  (void)common::GlobMatch(pat, txt);
  if (!common::GlobMatch("*", txt)) FailContract("GlobMatch '*' must match any text");
}

void FuzzCommands(const uint8_t* data, size_t size) {
  static constexpr std::array<const char*, 47> kCmds = {
      "APPEND", "DECR",      "DECRBY",   "DEL",        "EXISTS",  "EXPIRE",      "GET",
      "GETSET", "HDEL",      "HEXISTS",  "HGET",       "HGETALL", "HINCRBY",     "HKEYS",
      "HLEN",   "HMGET",     "HMSET",    "HSET",       "HSTRLEN", "HVALS",       "INCR",
      "INCRBY", "MGET",      "PTTL",     "SADD",       "SCAN",    "SCARD",       "SET",
      "SETNX",  "SISMEMBER", "SMEMBERS", "SMISMEMBER", "SPOP",    "SRANDMEMBER", "SREM",
      "STRLEN", "TTL",       "TYPE",     "ZADD",       "ZCARD",   "ZCOUNT",      "ZINCRBY",
      "ZRANGE", "ZRANK",     "ZREM",     "ZREVRANK",   "ZSCORE"};
  static constexpr std::array<const char*, 34> kTokens = {"k0",
                                                          "k1",
                                                          "k2",
                                                          "",
                                                          "0",
                                                          "-0.0",
                                                          "1",
                                                          "-1",
                                                          "5",
                                                          "9223372036854775807",
                                                          "-9223372036854775808",
                                                          "9223372036854775808",
                                                          "inf",
                                                          "-inf",
                                                          "+inf",
                                                          "nan",
                                                          "1e308",
                                                          "-1e308",
                                                          "1e-308",
                                                          "EX",
                                                          "PX",
                                                          "NX",
                                                          "XX",
                                                          "CH",
                                                          "GT",
                                                          "LT",
                                                          "INCR",
                                                          "BYSCORE",
                                                          "BYLEX",
                                                          "REV",
                                                          "LIMIT",
                                                          "WITHSCORES",
                                                          "MATCH",
                                                          "[a"};

  static cache::CacheEngine engine;
  static const bool init_once = []() {
    engine.DisableBinlog();
    return true;
  }();
  (void)init_once;
  static command::CommandDispatcher dispatcher;
  uint64_t now_us = (size > 0 && (data[0] & 1U)) ? (UINT64_MAX - 1000000ULL) : 10000000ULL;

  size_t pos = 1;
  std::string packed;
  std::vector<std::string> touched_keys;
  for (int step = 0; step < 32 && pos < size; ++step) {
    const uint8_t cmd_idx = data[pos++] % kCmds.size();
    const size_t nargs = (pos < size) ? (data[pos++] % 7U) : 0U;
    std::vector<std::string> args;
    args.reserve(1 + nargs);
    args.emplace_back(kCmds[cmd_idx]);
    for (size_t i = 0; i < nargs && pos < size; ++i) {
      const uint8_t sel = data[pos++];
      if (sel < 220) {
        args.emplace_back(kTokens[sel % kTokens.size()]);
      } else {
        const size_t len = (pos < size) ? (data[pos++] % 16U) : 0U;
        const size_t avail = std::min(len, size - pos);
        args.emplace_back(reinterpret_cast<const char*>(data + pos), avail);
        pos += avail;
      }
    }
    if (args.size() >= 2 && std::string_view(args[0]) != "SCAN") {
      touched_keys.push_back(args[1]);
    }

    std::vector<std::string_view> arg_views;
    arg_views.reserve(args.size());
    for (const auto& a : args) arg_views.emplace_back(a);
    packed.clear();
    dispatcher.Execute(arg_views, engine, now_us, &packed);
    if (packed.empty()) FailContract("Execute produced empty output");
    const auto resp = test::DecodeResp(packed);

    // Check universal black-box postconditions.
    if (args.size() == 3 && std::string_view(args[0]) == "SET" &&
        resp.type == test::ResponseType::kSimpleString && resp.text == "OK") {
      const auto g = test::Exec(dispatcher, engine, now_us, {"GET", args[1]});
      if (g.type != test::ResponseType::kBulkString || g.text != args[2]) {
        FailContract("Plain SET OK not immediately readable by GET at same timestamp");
      }
    }
    if (std::string_view(args[0]) == "ZRANGE" && resp.type == test::ResponseType::kArray) {
      bool with_scores = false;
      for (size_t i = 4; i < args.size(); ++i) {
        if (common::ToUpperAscii(args[i]) == "WITHSCORES") with_scores = true;
      }
      if (with_scores) {
        if (resp.elements.size() % 2 != 0) FailContract("ZRANGE WITHSCORES odd element count");
        for (size_t i = 1; i < resp.elements.size(); i += 2) {
          double sc = 0.0;
          if (!common::ParseRedisDouble(resp.elements[i].text, &sc) || std::isnan(sc)) {
            FailContract("ZRANGE WITHSCORES emitted non-finite score");
          }
        }
      }
    }
    if (now_us < UINT64_MAX - 500000ULL && pos < size) {
      now_us += static_cast<uint64_t>(data[pos] % 3U) * 500000ULL;
    }
  }
  for (const auto& k : touched_keys) {
    (void)engine.Del(k, 0);
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size == 0) return 0;
  const uint8_t target = data[0] & 3U;
  if (target == 0)
    FuzzRespCodec(data + 1, size - 1);
  else if (target == 1)
    FuzzWireDecoders(data + 1, size - 1);
  else if (target == 2)
    FuzzGlobMatch(data + 1, size - 1);
  else
    FuzzCommands(data + 1, size - 1);
  return 0;
}
