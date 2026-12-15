#include "cache/cache_engine.h"
#include "command/command_dispatcher.h"
#include "protocol/resp_codec.h"
#include "test_harness.h"

CACHE_TEST(RespPipelineExecutesThroughDispatcher) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  protocol::RespCodec codec;
  codec.AppendBytes("*3\r\n$3\r\nSET\r\n$1\r\na\r\n$1\r\n1\r\n*2\r\n$3\r\nGET\r\n$1\r\na\r\n");

  std::string out;
  std::vector<std::string_view> args;
  while (codec.NextCommandViews(&args)) {
    protocol::PackResponse(dispatcher.Execute(args, engine, 1000), &out);
  }
  codec.Compact();

  test::RequireEqual(out, "+OK\r\n$1\r\n1\r\n", "pipeline response");
}
