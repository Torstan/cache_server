#include "test_harness.h"

#include <limits>

#include "protocol/resp_codec.h"

using protocol::RespCodec;
using protocol::Response;

CACHE_TEST(RespCodecDoesNotAllocateTheConfiguredCeiling) {
  RespCodec codec(1024, 1024, std::numeric_limits<std::size_t>::max() - 2);
  codec.AppendBytes("*2\r\n$3\r\nGET\r\n$1\r\na\r\n");
  test::Require(codec.NextCommand().has_value(),
                "small requests use memory proportional to the request");
}

CACHE_TEST(RespCodecRejectsOversizedClientArrayBeforeReadingItsBody) {
  RespCodec codec(1024 * 1024, 1024, 1'000'000);
  codec.AppendBytes("*5000\r\n$3\r\nGET\r\n");
  auto command = codec.NextCommand([](std::string_view name, std::size_t count) {
    return name == "CACHE.REPL" || count <= 1024;
  });
  test::Require(!command && codec.HasProtocolError(),
                "ordinary requests cannot consume the replication array allowance");
}

CACHE_TEST(RespCodecParsesPipelineCommands) {
  RespCodec codec;
  codec.AppendBytes("*2\r\n$3\r\nGET\r\n$1\r\na\r\n*3\r\n$3\r\nSET\r\n$1\r\nb\r\n$1\r\nc\r\n");

  auto first = codec.NextCommand();
  test::Require(first.has_value(), "first command is available");
  test::RequireEqual(first->args[0], "GET", "first command name");
  test::RequireEqual(first->args[1], "a", "first key");

  auto second = codec.NextCommand();
  test::Require(second.has_value(), "second command is available");
  test::RequireEqual(second->args[0], "SET", "second command name");
  test::RequireEqual(second->args[2], "c", "second value");
}

CACHE_TEST(RespCodecPacksResponses) {
  std::string out;
  protocol::PackResponse(Response::SimpleString("OK"), &out);
  protocol::PackResponse(Response::Integer(2), &out);
  protocol::PackResponse(Response::BulkString("abc"), &out);
  protocol::PackResponse(Response::NullBulk(), &out);
  test::RequireEqual(out, "+OK\r\n:2\r\n$3\r\nabc\r\n$-1\r\n", "packed RESP");
}

CACHE_TEST(RespCodecHonorsConfiguredArrayLimit) {
  RespCodec codec(1024 * 1024, 1024, 300);
  std::string command = "*300\r\n";
  for (int i = 0; i < 300; ++i) {
    command += "$1\r\na\r\n";
  }

  test::Require(codec.AppendBytes(command), "large command appends");
  auto parsed = codec.NextCommand();
  test::Require(parsed.has_value(), "large command parses");
  test::Require(parsed->args.size() == 300, "configured array limit is honored");
}

CACHE_TEST(RespCodecDefaultLimitsAcceptRedisUnitBigPayload) {
  RespCodec codec;
  std::string payload(4 * 1000 * 1000, 'x');
  std::string command = "*3\r\n$3\r\nSET\r\n$3\r\nbig\r\n$";
  command += std::to_string(payload.size());
  command += "\r\n";
  command += payload;
  command += "\r\n";

  test::Require(codec.AppendBytes(command), "big payload appends");
  auto parsed = codec.NextCommand();
  test::Require(parsed.has_value(), "big payload command parses");
  test::RequireEqual(parsed->args[0], "SET", "big payload command name");
  test::RequireEqual(parsed->args[1], "big", "big payload key");
  test::Require(parsed->args[2].size() == payload.size(),
                "big payload value length is preserved");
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
  auto parsed = codec.NextCommand();
  test::Require(parsed.has_value(), "wide hash command parses");
  test::RequireEqual(parsed->args[0], "HSET", "wide hash command name");
  test::Require(parsed->args.size() == 258,
                "wide hash command preserves every argument");
}

CACHE_TEST(RespCodecParsesCommandAtArrayLimit) {
  RespCodec codec(1024 * 1024, 1024, 1024);
  std::string command = "*1024\r\n";
  for (int i = 0; i < 1024; ++i) {
    command += "$1\r\na\r\n";
  }

  test::Require(codec.AppendBytes(command), "limit-sized command appends");
  auto parsed = codec.NextCommand();
  test::Require(parsed.has_value(), "limit-sized command parses");
  test::Require(parsed->args.size() == 1024,
                "array at configured limit preserves every argument");
}

CACHE_TEST(RespCodecNextCommandViewsParsesPipelineAndTrailingPartial) {
  RespCodec codec;
  std::vector<std::string_view> views;
  test::Require(
      codec.AppendBytes("*2\r\n$3\r\nGET\r\n$1\r\na\r\n"
                        "*3\r\n$3\r\nSET\r\n$1\r\nb\r\n$3\r\nxyz\r\n"
                        "*2\r\n$3\r\nGET\r\n$2\r\n"),
      "pipeline with trailing partial appends");

  test::Require(codec.NextCommandViews(&views), "first view command parses");
  test::Require(views.size() == 2 && views[0] == "GET" && views[1] == "a",
                "first view command args match");

  test::Require(codec.NextCommandViews(&views), "second view command parses");
  test::Require(
      views.size() == 3 && views[0] == "SET" && views[1] == "b" && views[2] == "xyz",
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
    test::Require(codec.NextCommandViews(&views) && views.empty() &&
                      !codec.HasProtocolError(),
                  "empty array parses cleanly");
  }
}
