#include "protocol/resp_codec.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "test_harness.h"

using protocol::RespCodec;

CACHE_TEST(RespCodecDoesNotAllocateTheConfiguredCeiling) {
  RespCodec codec(1024, 1024, std::numeric_limits<std::size_t>::max() - 2);
  codec.AppendBytes("*2\r\n$3\r\nGET\r\n$1\r\na\r\n");
  std::vector<std::string_view> views;
  test::Require(codec.NextCommandViews(&views),
                "small requests use memory proportional to the request");
}

CACHE_TEST(RespCodecRejectsOversizedClientArrayBeforeReadingItsBody) {
  RespCodec codec(std::size_t{1024} * 1024, 1024, 1'000'000);
  codec.AppendBytes("*5000\r\n$3\r\nGET\r\n");
  std::vector<std::string_view> views;
  const bool ok = codec.NextCommandViews(&views, [](std::string_view name, std::size_t count) {
    return name == "CACHE.REPL" || count <= 1024;
  });
  test::Require(!ok && codec.HasProtocolError(),
                "ordinary requests cannot consume the replication array allowance");
}

CACHE_TEST(RespCodecParsesPipelineCommands) {
  RespCodec codec;
  codec.AppendBytes("*2\r\n$3\r\nGET\r\n$1\r\na\r\n*3\r\n$3\r\nSET\r\n$1\r\nb\r\n$1\r\nc\r\n");

  std::vector<std::string_view> first;
  test::Require(codec.NextCommandViews(&first), "first command is available");
  test::RequireEqual(first[0], "GET", "first command name");
  test::RequireEqual(first[1], "a", "first key");

  std::vector<std::string_view> second;
  test::Require(codec.NextCommandViews(&second), "second command is available");
  test::RequireEqual(second[0], "SET", "second command name");
  test::RequireEqual(second[2], "c", "second value");
}

CACHE_TEST(RespCodecPacksResponses) {
  std::string out;
  protocol::AppendSimpleStringFast("OK", &out);
  protocol::AppendIntegerFast(2, &out);
  protocol::AppendBulkStringFast("abc", &out);
  protocol::AppendNullBulkFast(&out);
  protocol::AppendErrorFast("ERR boom", &out);
  protocol::AppendArrayHeaderFast(3, &out);
  test::RequireEqual(out, "+OK\r\n:2\r\n$3\r\nabc\r\n$-1\r\n-ERR boom\r\n*3\r\n", "packed RESP");
}

CACHE_TEST(RespCodecHonorsConfiguredArrayLimit) {
  RespCodec codec(std::size_t{1024} * 1024, 1024, 300);
  std::string command = "*300\r\n";
  for (int i = 0; i < 300; ++i) {
    command += "$1\r\na\r\n";
  }

  test::Require(codec.AppendBytes(command), "large command appends");
  std::vector<std::string_view> parsed;
  test::Require(codec.NextCommandViews(&parsed), "large command parses");
  test::Require(parsed.size() == 300, "configured array limit is honored");
}

CACHE_TEST(RespCodecDefaultLimitsAcceptRedisUnitBigPayload) {
  RespCodec codec;
  std::string payload(std::size_t{4} * 1000 * 1000, 'x');
  std::string command = "*3\r\n$3\r\nSET\r\n$3\r\nbig\r\n$";
  command += std::to_string(payload.size());
  command += "\r\n";
  command += payload;
  command += "\r\n";

  test::Require(codec.AppendBytes(command), "big payload appends");
  std::vector<std::string_view> parsed;
  test::Require(codec.NextCommandViews(&parsed), "big payload command parses");
  test::RequireEqual(parsed[0], "SET", "big payload command name");
  test::RequireEqual(parsed[1], "big", "big payload key");
  test::Require(parsed[2].size() == payload.size(), "big payload value length is preserved");
}

CACHE_TEST(RespCodecDefaultLimitsAcceptRedisUnitWideHashCommand) {
  RespCodec codec;
  std::string command = "*258\r\n$4\r\nHSET\r\n$7\r\nbighash\r\n";
  for (int i = 0; i < 128; ++i) {
    const std::string field = "field:" + std::to_string(i);
    const std::string value = "value:" + std::to_string(i);
    command += "$" + std::to_string(field.size()) + "\r\n" + field + "\r\n";
    command += "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
  }

  test::Require(codec.AppendBytes(command), "wide hash command appends");
  std::vector<std::string_view> parsed;
  test::Require(codec.NextCommandViews(&parsed), "wide hash command parses");
  test::RequireEqual(parsed[0], "HSET", "wide hash command name");
  test::Require(parsed.size() == 258, "wide hash command preserves every argument");
}

CACHE_TEST(RespCodecParsesCommandAtArrayLimit) {
  RespCodec codec(std::size_t{1024} * 1024, 1024, 1024);
  std::string command = "*1024\r\n";
  for (int i = 0; i < 1024; ++i) {
    command += "$1\r\na\r\n";
  }

  test::Require(codec.AppendBytes(command), "limit-sized command appends");
  std::vector<std::string_view> parsed;
  test::Require(codec.NextCommandViews(&parsed), "limit-sized command parses");
  test::Require(parsed.size() == 1024, "array at configured limit preserves every argument");
}

CACHE_TEST(RespCodecNextCommandViewsParsesPipelineAndTrailingPartial) {
  RespCodec codec;
  std::vector<std::string_view> views;
  test::Require(codec.AppendBytes("*2\r\n$3\r\nGET\r\n$1\r\na\r\n"
                                  "*3\r\n$3\r\nSET\r\n$1\r\nb\r\n$3\r\nxyz\r\n"
                                  "*2\r\n$3\r\nGET\r\n$2\r\n"),
                "pipeline with trailing partial appends");

  test::Require(codec.NextCommandViews(&views), "first view command parses");
  test::Require(views.size() == 2 && views[0] == "GET" && views[1] == "a",
                "first view command args match");

  test::Require(codec.NextCommandViews(&views), "second view command parses");
  test::Require(views.size() == 3 && views[0] == "SET" && views[1] == "b" && views[2] == "xyz",
                "second view command args match");

  test::Require(!codec.NextCommandViews(&views) && !codec.HasProtocolError(),
                "trailing partial waits for more bytes");
  test::Require(codec.BufferedBytes() == 17, "buffered bytes reflects unread tail");

  codec.Compact();
  test::Require(codec.BufferedBytes() == 17, "compact preserves unread tail");
  test::Require(codec.AppendBytes("ok\r\n"), "remaining bytes append");
  test::Require(codec.NextCommandViews(&views), "completed partial command parses");
  test::Require(views.size() == 2 && views[0] == "GET" && views[1] == "ok",
                "completed partial command args match");
  codec.Compact();
  test::Require(codec.BufferedBytes() == 0, "compact clears fully consumed stream");
}

CACHE_TEST(RespCodecViewsEnforceStreamLimitAfterConsuming) {
  RespCodec codec(32, 32, 16);
  std::vector<std::string_view> views;
  test::Require(codec.AppendBytes("*2\r\n$3\r\nGET\r\n$1\r\na\r\n"),
                "20-byte command fits within 32-byte stream limit");
  test::Require(codec.NextCommandViews(&views), "command parses");
  // Even before explicit Compact(), consumed bytes do not count against stream limit.
  test::Require(codec.AppendBytes("*2\r\n$3\r\nGET\r\n$1\r\nb\r\n"),
                "second 20-byte command fits after first is consumed");
  test::Require(codec.NextCommandViews(&views), "second command parses");
  test::Require(views.size() == 2 && views[1] == "b", "second key matches");

  // Unread partial tail with read_offset_ > 0 triggers auto-compact in AppendBytes.
  RespCodec partial(32, 32, 16);
  test::Require(partial.AppendBytes("*2\r\n$3\r\nGET\r\n$1\r\na\r\n*2\r\n$3\r\n"),
                "command plus 8-byte partial tail fits in 32-byte limit");
  test::Require(partial.NextCommandViews(&views), "leading command parses");
  test::Require(partial.BufferedBytes() == 8, "partial tail remains buffered");
  test::Require(partial.AppendBytes("GET\r\n$1\r\nb\r\n"),
                "remaining 12 bytes compact unread tail and fit within 32-byte limit");
  test::Require(partial.NextCommandViews(&views), "completed partial command parses");
  test::Require(views.size() == 2 && views[0] == "GET" && views[1] == "b",
                "auto-compacted partial command args match");
}

CACHE_TEST(RespCodecRejectsInvalidBulkElementsAndTrailers) {
  {
    RespCodec codec;
    std::vector<std::string_view> views;
    codec.AppendBytes("*1\r\n$-1\r\n");
    test::Require(!codec.NextCommandViews(&views) && codec.HasProtocolError(),
                  "null bulk string element is rejected");
  }
  {
    RespCodec codec;
    std::vector<std::string_view> views;
    codec.AppendBytes("*2\r\n$3\r\nGET\r\n$-1\r\n");
    test::Require(!codec.NextCommandViews(&views) && codec.HasProtocolError(),
                  "short trailing null bulk element is rejected instead of waiting");
  }
  {
    RespCodec codec;
    std::vector<std::string_view> views;
    codec.AppendBytes("*2\r\n$3\r\nGET\r\n:1\r\n");
    test::Require(!codec.NextCommandViews(&views) && codec.HasProtocolError(),
                  "short trailing integer element is rejected instead of waiting");
  }
  {
    RespCodec codec;
    std::vector<std::string_view> views;
    codec.AppendBytes("*1\r\n+PING\r\n");
    test::Require(!codec.NextCommandViews(&views) && codec.HasProtocolError(),
                  "simple string array element is rejected");
  }
  {
    RespCodec codec;
    std::vector<std::string_view> views;
    codec.AppendBytes("*1\r\n$2\r\nabXX");
    test::Require(!codec.NextCommandViews(&views) && codec.HasProtocolError(),
                  "bad bulk trailer is rejected");
  }
  {
    RespCodec codec;
    std::vector<std::string_view> views;
    codec.AppendBytes("*0\r\n");
    test::Require(codec.NextCommandViews(&views) && views.empty() && !codec.HasProtocolError(),
                  "empty array parses cleanly");
  }
}

CACHE_TEST(RespCodecFastCommandParsesGetAndSetAndFallsBackCleanly) {
  RespCodec codec;
  test::Require(
      codec.AppendBytes("*2\r\n$3\r\nget\r\n$0\r\n\r\n"
                        "*2\r\n$3\r\nGeT\r\n$3\r\nfoo\r\n"
                        "*3\r\n$3\r\nsEt\r\n$1\r\nk\r\n$0\r\n\r\n"
                        "*3\r\n$3\r\nSET\r\n$4\r\nkey1\r\n$5\r\nval01\r\n"
                        "*5\r\n$3\r\nSET\r\n$1\r\nx\r\n$1\r\n1\r\n$2\r\nEX\r\n$2\r\n10\r\n"
                        "*2\r\n$3\r\nGET\r\n$4\r\nab"),
      "fast-path mixed pipeline appends");

  auto c1 = codec.TryNextFastCommand();
  test::Require(c1.kind == protocol::FastCommandKind::kGet && c1.key.empty(),
                "lowercase GET with empty key uses fast path");
  auto c2 = codec.TryNextFastCommand();
  test::Require(c2.kind == protocol::FastCommandKind::kGet && c2.key == "foo",
                "mixed-case GET uses fast path");
  auto c3 = codec.TryNextFastCommand();
  test::Require(c3.kind == protocol::FastCommandKind::kSet && c3.key == "k" && c3.value.empty(),
                "mixed-case SET with empty value uses fast path");
  auto c4 = codec.TryNextFastCommand();
  test::Require(
      c4.kind == protocol::FastCommandKind::kSet && c4.key == "key1" && c4.value == "val01",
      "plain 3-arg SET uses fast path");

  // 5-arg SET with EX option falls back to generic parser without advancing.
  auto c5 = codec.TryNextFastCommand();
  test::Require(c5.kind == protocol::FastCommandKind::kNone,
                "SET with options falls back to NextCommandViews");
  std::vector<std::string_view> views;
  test::Require(codec.NextCommandViews(&views) && views.size() == 5 && views[3] == "EX",
                "generic parser handles SET with options");

  // Incomplete GET falls back and waits for more bytes.
  test::Require(codec.TryNextFastCommand().kind == protocol::FastCommandKind::kNone,
                "truncated GET returns kNone");
  test::Require(!codec.NextCommandViews(&views) && !codec.HasProtocolError(),
                "truncated GET waits for more bytes");
  test::Require(codec.AppendBytes("cd\r\n"), "remaining bytes arrive");
  auto c6 = codec.TryNextFastCommand();
  test::Require(c6.kind == protocol::FastCommandKind::kGet && c6.key == "abcd",
                "completed GET parses on fast path");

  // Malformed trailer, bulk limit, and array limit fall back to exact protocol errors.
  {
    RespCodec bad;
    bad.AppendBytes("*2\r\n$3\r\nGET\r\n$2\r\nabXX");
    test::Require(bad.TryNextFastCommand().kind == protocol::FastCommandKind::kNone &&
                      !bad.HasProtocolError(),
                  "bad trailer does not swallow error in fast path");
    test::Require(!bad.NextCommandViews(&views) && bad.HasProtocolError() &&
                      bad.ProtocolError() == "invalid bulk trailer",
                  "generic fallback reports exact bulk trailer error");
  }
  {
    RespCodec small_bulk(1024, 4, 16);
    small_bulk.AppendBytes("*2\r\n$3\r\nGET\r\n$5\r\nabcde\r\n");
    test::Require(small_bulk.TryNextFastCommand().kind == protocol::FastCommandKind::kNone,
                  "oversized bulk falls back");
    test::Require(!small_bulk.NextCommandViews(&views) && small_bulk.HasProtocolError() &&
                      small_bulk.ProtocolError() == "bulk length limit",
                  "generic fallback enforces max_bulk_bytes");
  }
  {
    RespCodec small_bulk_leading_zero(1024, 4, 16);
    small_bulk_leading_zero.AppendBytes("*2\r\n$3\r\nGET\r\n$05\r\nabcde\r\n");
    test::Require(
        small_bulk_leading_zero.TryNextFastCommand().kind == protocol::FastCommandKind::kNone,
        "leading-zero oversized bulk falls back without unsigned underflow");
    test::Require(!small_bulk_leading_zero.NextCommandViews(&views) &&
                      small_bulk_leading_zero.HasProtocolError() &&
                      small_bulk_leading_zero.ProtocolError() == "bulk length limit",
                  "generic fallback rejects leading-zero oversized bulk");
  }
  {
    RespCodec tiny_array(1024, 1024, 2);
    tiny_array.AppendBytes("*3\r\n$3\r\nSET\r\n$1\r\na\r\n$1\r\nb\r\n");
    test::Require(tiny_array.TryNextFastCommand().kind == protocol::FastCommandKind::kNone,
                  "array exceeding max_array_elements falls back");
    test::Require(!tiny_array.NextCommandViews(&views) && tiny_array.HasProtocolError(),
                  "generic fallback enforces max_array_elements");
  }
}

CACHE_TEST(RespCodecFastPackersMatchStandardWireFormat) {
  std::string out;
  for (std::size_t len : {std::size_t{0}, std::size_t{3}, std::size_t{9}, std::size_t{10},
                          std::size_t{16}, std::size_t{99}, std::size_t{100}, std::size_t{4096}}) {
    const std::string payload(len, 'z');
    out.clear();
    protocol::AppendBulkStringFast(payload, &out);
    std::string expected;
    redis::PackBulkString(payload, &expected);
    test::RequireEqual(out, expected, "AppendBulkStringFast matches redis::PackBulkString");
  }

  for (std::size_t count : {std::size_t{0}, std::size_t{1}, std::size_t{31}, std::size_t{32},
                            std::size_t{33}, std::size_t{100}}) {
    out.clear();
    protocol::AppendOkRun(count, &out);
    std::string expected;
    for (std::size_t i = 0; i < count; ++i) expected += "+OK\r\n";
    test::RequireEqual(out, expected, "AppendOkRun matches repeated +OK\\r\\n");
  }

  out.clear();
  protocol::AppendIntegerFast(0, &out);
  protocol::AppendIntegerFast(-1, &out);
  protocol::AppendIntegerFast(std::numeric_limits<std::int64_t>::min(), &out);
  protocol::AppendIntegerFast(std::numeric_limits<std::int64_t>::max(), &out);
  test::RequireEqual(out, ":0\r\n:-1\r\n:-9223372036854775808\r\n:9223372036854775807\r\n",
                     "AppendIntegerFast handles edge integers");
}

CACHE_TEST(RespCodecPrepareAndCommitZeroCopyReadMatchesAppendBytes) {
  auto feed_zero_copy = [](RespCodec* codec, std::string_view chunk) -> bool {
    std::size_t off = 0;
    while (off < chunk.size()) {
      char* ptr = nullptr;
      std::size_t cap = 0;
      if (!codec->PrepareReadBuffer(chunk.size() - off, &ptr, &cap)) return false;
      const std::size_t take = std::min(cap, chunk.size() - off);
      std::memcpy(ptr, chunk.data() + off, take);
      codec->CommitReadBytes(take);
      off += take;
    }
    return true;
  };

  // Pipelined GET/SET split across arbitrary read boundaries.
  RespCodec codec;
  const std::string wire =
      "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n*2\r\n$3\r\nGET\r\n$2\r\nk1\r\n";
  test::Require(feed_zero_copy(&codec, wire.substr(0, 11)), "partial head zero-copy feed succeeds");
  test::Require(codec.TryNextFastCommand().kind == protocol::FastCommandKind::kNone,
                "incomplete SET waits for more bytes");
  test::Require(feed_zero_copy(&codec, wire.substr(11)), "tail zero-copy feed succeeds");
  const auto c1 = codec.TryNextFastCommand();
  const auto c2 = codec.TryNextFastCommand();
  test::Require(c1.kind == protocol::FastCommandKind::kSet && c1.key == "k1" && c1.value == "v1",
                "zero-copy read parses SET");
  test::Require(c2.kind == protocol::FastCommandKind::kGet && c2.key == "k1",
                "zero-copy read parses GET");
  codec.Compact();
  test::Require(codec.BufferedBytes() == 0, "compact clears consumed bytes");

  // Large payload (> 64 KiB) grows and shrinks cleanly on Compact().
  const std::string big_val(std::size_t{80} * 1024, 'b');
  const std::string big_cmd = "*3\r\n$3\r\nSET\r\n$3\r\nbig\r\n$" + std::to_string(big_val.size()) +
                              "\r\n" + big_val + "\r\n";
  test::Require(feed_zero_copy(&codec, big_cmd), "large zero-copy feed succeeds");
  const auto c3 = codec.TryNextFastCommand();
  test::Require(c3.kind == protocol::FastCommandKind::kSet && c3.value == big_val,
                "large zero-copy SET preserves full payload");
  codec.Compact();
  test::Require(codec.BufferedBytes() == 0, "large buffer compacts cleanly");

  // Exact max_stream_bytes_ boundary enforcement.
  RespCodec bounded(24, 24, 8);
  const std::string exact_24 = "*2\r\n$3\r\nGET\r\n$4\r\nabcd\r\n";  // 23 bytes
  test::Require(feed_zero_copy(&bounded, exact_24), "command within stream limit fits");
  const auto c4 = bounded.TryNextFastCommand();
  test::Require(c4.kind == protocol::FastCommandKind::kGet && c4.key == "abcd",
                "bounded zero-copy read parses command");
  bounded.Compact();

  const std::string oversized_partial(24, 'a');
  test::Require(feed_zero_copy(&bounded, oversized_partial), "fills stream up to limit");
  char* ptr = nullptr;
  std::size_t cap = 0;
  test::Require(!bounded.PrepareReadBuffer(8, &ptr, &cap) && bounded.HasProtocolError(),
                "PrepareReadBuffer rejects stream once max_stream_bytes_ is full");
}
