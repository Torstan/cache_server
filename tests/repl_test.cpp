#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/binlog.h"
#include "cache/cache_engine.h"
#include "cache/redis_object.h"
#include "command/command_dispatcher.h"
#include "common/hash.h"
#include "conn_util/socket_utils.h"
#include "protocol/resp_codec.h"
#include "redis/resp.h"
#include "repl/master_replication_worker.h"
#include "repl/master_replicator.h"
#include "repl/repl_frame.h"
#include "repl/slave_replicator.h"
#include "repl/snapshot_codec.h"
#include "resp_test_utils.h"
#include "test_harness.h"

namespace {

cache::BinlogRecord MakeRecord(std::uint64_t seq, std::vector<std::string> args,
                               std::uint64_t written_at_us = 0, std::uint64_t deadline_us = 0) {
  cache::BinlogRecord record;
  record.seq = seq;
  record.args = std::move(args);
  record.written_at_us = written_at_us;
  record.deadline_us = deadline_us;
  return record;
}

void WriteString(cache::CacheEngine& engine, std::string_view key, std::string_view value,
                 std::uint64_t now_us) {
  engine.MutateKey(
      key,
      [value](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString(value)};
      },
      [key, value]() { return MakeRecord(0, {"SET", std::string(key), std::string(value)}); },
      now_us);
}

std::string FindKeyForSlotAtLeast(std::size_t min_slot) {
  for (std::size_t i = 0;; ++i) {
    std::string key = "slot-key-" + std::to_string(i);
    if (common::SlotForKey(key) >= min_slot) {
      return key;
    }
  }
}

std::vector<std::string> FindKeysForSlotsBelow(std::size_t max_slot) {
  std::vector<std::string> keys(max_slot);
  std::size_t found = 0;
  for (std::size_t i = 0; found < max_slot; ++i) {
    std::string key = "low-slot-key-" + std::to_string(i);
    const std::size_t slot = common::SlotForKey(key);
    if (slot < max_slot && keys[slot].empty()) {
      keys[slot] = std::move(key);
      ++found;
    }
  }
  return keys;
}

void RequireString(cache::CacheEngine& engine, std::string_view key, std::uint64_t now_us,
                   std::string_view expected) {
  auto obj = test::GetObject(engine, key, now_us);
  test::Require(obj.has_value(), "string key exists");
  test::Require(obj->Type() == cache::RedisObjectType::kString, "object is string");
  const cache::PackedString* value = obj->StringValue();
  test::Require(value != nullptr, "string value pointer exists");
  test::RequireEqual(value->ToString(), expected, "string value");
}

std::vector<repl::Frame> DataFrames(const std::vector<repl::Frame>& frames) {
  test::Require(frames.size() >= 2, "poll batch has BEGIN and DONE");
  test::Require(frames.front().subcmd == repl::Subcmd::kBegin, "batch starts with BEGIN");
  test::Require(frames.back().subcmd == repl::Subcmd::kDone, "batch ends with DONE");
  std::vector<repl::Frame> data;
  for (std::size_t i = 1; i + 1 < frames.size(); ++i) {
    data.push_back(frames[i]);
  }
  return data;
}

void ApplyBatch(repl::SlaveReplicator& slave, const std::vector<repl::Frame>& frames) {
  test::Require(frames.size() >= 2, "batch has BEGIN and DONE");
  for (const repl::Frame& frame : frames) {
    test::Require(slave.EnqueueFrame(frame), "replica accepts batch frame");
  }
}

}  // namespace

CACHE_TEST(ReplFrameRoundTripsLogAndCommandArgs) {
  for (const auto& args : std::vector<std::vector<std::string>>{
           {"SET", "k", "v"},
           {"DEL", "mykey"},
       }) {
    repl::Frame frame = repl::Frame::Log("session-2", 5, MakeRecord(42, args));
    auto decoded = repl::DecodeFrame(repl::EncodeFrame(frame));

    test::Require(decoded.has_value(), "LOG frame decodes");
    test::Require(decoded->subcmd == repl::Subcmd::kLog, "is LOG frame");
    test::RequireEqual(decoded->session_id, "session-2", "session id preserved");
    test::Require(decoded->slot_id == 5, "slot_id preserved");
    test::Require(decoded->record.seq == 42, "seq preserved");
    test::Require(decoded->record.args == args, "command args round trip");
  }
}

CACHE_TEST(ReplFrameDecodesUnknownCommandNameDirectly) {
  std::string wire;
  redis::PackArrayHeader(10, &wire);
  redis::PackBulkString("CACHE.REPL", &wire);
  redis::PackBulkString("LOG", &wire);
  redis::PackBulkString("test-session", &wire);
  redis::PackBulkString("5", &wire);
  redis::PackBulkString("42", &wire);
  redis::PackBulkString("1000", &wire);
  redis::PackBulkString("0", &wire);
  redis::PackBulkString("2", &wire);
  redis::PackBulkString("CUSTOM.WRITE", &wire);
  redis::PackBulkString("mykey", &wire);

  auto decoded = repl::DecodeFrame(wire);
  test::Require(decoded.has_value(), "unknown command frame decodes");
  test::Require(decoded->subcmd == repl::Subcmd::kLog, "is LOG frame");
  test::Require(decoded->slot_id == 5, "slot_id preserved");
  test::Require(decoded->record.seq == 42, "seq preserved");
  test::Require(decoded->record.args.size() == 2, "args count");
  test::RequireEqual(decoded->record.args[0], "CUSTOM.WRITE", "command name");
  test::RequireEqual(decoded->record.args[1], "mykey", "key");
}

CACHE_TEST(ReplFrameRejectsMismatchedCommandElement) {
  std::string wire;
  redis::PackArrayHeader(11, &wire);
  redis::PackBulkString("CACHE.REPL", &wire);
  redis::PackBulkString("LOG", &wire);
  redis::PackBulkString("test-session", &wire);
  redis::PackBulkString("5", &wire);
  redis::PackBulkString("42", &wire);
  redis::PackBulkString("DEL", &wire);
  redis::PackBulkString("0", &wire);
  redis::PackBulkString("3", &wire);
  redis::PackBulkString("SET", &wire);
  redis::PackBulkString("mykey", &wire);
  redis::PackBulkString("myvalue", &wire);

  test::Require(!repl::DecodeFrame(wire).has_value(), "mismatched command element is rejected");
}

CACHE_TEST(ReplFrameRoundTripsEmptyArgsLog) {
  repl::Frame frame = repl::Frame::Log("test-session", 5, MakeRecord(42, {}));
  std::string wire = repl::EncodeFrame(frame);
  auto decoded = repl::DecodeFrame(wire);

  test::Require(decoded.has_value(), "empty-args frame decodes");
  test::Require(decoded->subcmd == repl::Subcmd::kLog, "is LOG frame");
  test::Require(decoded->slot_id == 5, "slot_id preserved");
  test::Require(decoded->record.seq == 42, "seq preserved");
  test::Require(decoded->record.args.empty(), "args remain empty");

  std::array<redis::RespValue, 16> scratch{};
  redis::RespResult parsed = redis::UnpackOne(wire, scratch.data(), scratch.size(), {});
  test::Require(parsed.status == redis::RespStatus::kOk, "encoded frame parses");
  test::Require(parsed.value != nullptr, "encoded frame has value");
  test::Require(parsed.value->type == redis::RespType::kArray, "encoded frame array");
  test::Require(parsed.value->element_count == 8, "empty args log element count");
  test::Require(parsed.value->elements[5].type == redis::RespType::kBulkString,
                "written_at_us field is bulk string");
  test::Require(parsed.value->elements[5].text == "0", "empty args log preserves zero timestamp");
}

CACHE_TEST(ReplFrameRejectsUnknownSubcommandAndMalformedDoneCount) {
  {
    std::string wire;
    redis::PackArrayHeader(4, &wire);
    redis::PackBulkString("CACHE.REPL", &wire);
    redis::PackBulkString("ACK", &wire);
    redis::PackBulkString("test-session", &wire);
    redis::PackBulkString("999999999999999999", &wire);
    test::Require(!repl::DecodeFrame(wire).has_value(), "unknown subcommand is rejected");
  }
  {
    std::string wire;
    redis::PackArrayHeader(4, &wire);
    redis::PackBulkString("CACHE.REPL", &wire);
    redis::PackBulkString("DONE", &wire);
    redis::PackBulkString("test-session", &wire);
    redis::PackBulkString("999999999999999999", &wire);
    test::Require(!repl::DecodeFrame(wire).has_value(), "malformed DONE count is rejected");
  }
}

CACHE_TEST(ReplFrameRoundTripsHelloSnapshotAndDone) {
  {
    repl::Frame frame =
        repl::Frame::Hello("replica-a", repl::kProtocolVersion, "old-session", {{3, 7}, {5, 9}});
    auto decoded = repl::DecodeFrame(repl::EncodeFrame(frame));
    test::Require(decoded.has_value(), "HELLO decodes");
    test::Require(decoded->subcmd == repl::Subcmd::kHello, "is HELLO");
    test::RequireEqual(decoded->replica_id, "replica-a", "replica id");
    test::Require(decoded->proto_version == repl::kProtocolVersion, "protocol version");
    test::RequireEqual(decoded->session_id, "old-session", "previous session");
    test::Require(decoded->slot_positions.size() == 2, "slot count");
    test::Require(decoded->slot_positions[0].first == 3, "first slot id");
    test::Require(decoded->slot_positions[0].second == 7, "first seq");
  }
  {
    repl::Frame frame = repl::Frame::Snapshot("session-1", 11, 42, "payload");
    auto decoded = repl::DecodeFrame(repl::EncodeFrame(frame));
    test::Require(decoded.has_value(), "SNAPSHOT decodes");
    test::Require(decoded->subcmd == repl::Subcmd::kSnapshot, "is SNAPSHOT");
    test::RequireEqual(decoded->session_id, "session-1", "session id");
    test::Require(decoded->slot_id == 11, "slot id");
    test::Require(decoded->base_seq == 42, "base seq");
    test::RequireEqual(decoded->snapshot_payload, "payload", "payload");
  }
  {
    repl::Frame frame = repl::Frame::Done("session-3", {{1, 2}, {2, 5}});
    auto decoded = repl::DecodeFrame(repl::EncodeFrame(frame));
    test::Require(decoded.has_value(), "DONE decodes");
    test::Require(decoded->subcmd == repl::Subcmd::kDone, "is DONE");
    test::RequireEqual(decoded->session_id, "session-3", "session id");
    test::Require(decoded->slot_positions.size() == 2, "done slots");
  }
}

CACHE_TEST(DecodeFrameRejectsHelloWithEmptyReplicaId) {
  const std::string wire =
      repl::EncodeFrame(repl::Frame::Hello("", repl::kProtocolVersion, "", {}));
  test::Require(!repl::DecodeFrame(wire).has_value(),
                "DecodeFrame rejects HELLO with empty replica_id");
}

CACHE_TEST(SlaveRequestsSnapshotForOutOfOrderLogs) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("s", true)), "begin session");

  const std::size_t slot = common::SlotForKey("k");
  test::Require(!slave.EnqueueFrame(repl::Frame::Log("s", slot, MakeRecord(2, {"SET", "k", "v2"}))),
                "seq2 gap is rejected");
  test::Require(!test::GetObject(engine, "k", 1000).has_value(), "seq2 waits for seq1");

  test::Require(!slave.EnqueueFrame(repl::Frame::Log("s", slot, MakeRecord(1, {"SET", "k", "v1"}))),
                "slot needing snapshot rejects later logs until resync");
  test::Require(!test::GetObject(engine, "k", 1000),
                "gap requires a snapshot before further replay");
  test::Require(slave.Positions()[slot].second == std::numeric_limits<std::uint64_t>::max(),
                "next poll explicitly requests resynchronization");
}

CACHE_TEST(SlaveApplyRejectsMalformedUnknownAndReadLogs) {
  const std::uint64_t now_us = 1000;
  for (const auto& bad_args : std::vector<std::vector<std::string>>{
           {"SET", "k"},
           {"NO_SUCH_COMMAND", "k", "v"},
           {"GET", "k"},
       }) {
    cache::CacheEngine engine;
    repl::SlaveReplicator slave(&engine);
    test::Require(slave.EnqueueFrame(repl::Frame::Begin("test-session", true)), "begin session");
    const std::size_t slot = common::SlotForKey("k");

    auto frame = repl::Frame::Log("test-session", slot, MakeRecord(1, bad_args));
    auto decoded = repl::DecodeFrame(repl::EncodeFrame(frame));
    test::Require(decoded.has_value(), "frame decodes");
    test::Require(!slave.EnqueueFrame(*decoded), "invalid replay command is rejected");
    test::Require(slave.Positions()[slot].second == std::numeric_limits<std::uint64_t>::max(),
                  "rejected log marks slot for resnapshot");
    test::Require(engine.SlotById(slot).PublishedSeq() == 0, "rejected log does not advance seq");
    test::Require(!test::GetObject(engine, "k", now_us).has_value(),
                  "rejected log does not mutate data");
  }
}

CACHE_TEST(SlaveApplyAdvancesSeqForSuccessfulNoOpWriteCommand) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  const std::uint64_t now_us = 1000;
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("s", true)), "begin session");

  const std::size_t slot = common::SlotForKey("s");
  test::Require(
      slave.EnqueueFrame(repl::Frame::Log("s", slot, MakeRecord(1, {"SADD", "s", "m"}, now_us))),
      "first SADD applies");
  test::Require(
      slave.EnqueueFrame(repl::Frame::Log("s", slot, MakeRecord(2, {"SADD", "s", "m"}, now_us))),
      "duplicate SADD applies");

  test::Require(slave.Positions()[slot].second == 2,
                "successful write command advances seq even when response is 0");
  test::Require(engine.SlotById(slot).PublishedSeq() == 2, "slot published seq tracks no-op write");
  auto obj = test::GetObject(engine, "s", now_us);
  test::Require(obj.has_value() && obj->Type() == cache::RedisObjectType::kSet,
                "set type is preserved");
  test::Require(obj->Set()->Contains(cache::PackedString("m")), "member remains present");
}

CACHE_TEST(SlaveApplyDecodedDelFrame) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("test-session", true)), "begin session");
  const std::uint64_t now_us = 1000;
  const std::size_t slot = common::SlotForKey("k");

  test::Require(slave.EnqueueFrame(repl::Frame::Log("test-session", slot,
                                                    MakeRecord(1, {"SET", "k", "v"}, now_us))),
                "initial SET applies");
  repl::Frame del_frame =
      repl::Frame::Log("test-session", slot, MakeRecord(2, {"DEL", "k"}, now_us));
  auto decoded = repl::DecodeFrame(repl::EncodeFrame(del_frame));
  test::Require(decoded.has_value(), "DEL frame decodes");

  test::Require(slave.EnqueueFrame(*decoded), "decoded DEL frame applies");
  test::Require(!test::GetObject(engine, "k", now_us).has_value(), "decoded DEL removes key");
  test::Require(slave.Positions()[slot].second == 2, "DEL advances applied seq");
}

CACHE_TEST(SlaveApplyRejectsFrameSlotKeyMismatch) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("test-session", true)), "begin session");
  const std::uint64_t now_us = 1000;
  const std::string key = "slot_mismatch_key";
  const std::size_t key_slot = common::SlotForKey(key);
  const std::size_t frame_slot = key_slot == 0 ? 1 : 0;

  repl::Frame frame =
      repl::Frame::Log("test-session", frame_slot, MakeRecord(1, {"SET", key, "v"}, now_us));
  auto decoded = repl::DecodeFrame(repl::EncodeFrame(frame));
  test::Require(decoded.has_value(), "frame decodes");

  test::Require(!slave.EnqueueFrame(*decoded), "mismatched frame slot is rejected");
  test::Require(slave.Positions()[frame_slot].second == std::numeric_limits<std::uint64_t>::max(),
                "mismatched frame slot triggers resync");
  test::Require(!test::GetObject(engine, key, now_us).has_value(),
                "mismatched frame slot does not mutate key");
}

CACHE_TEST(ReplEndToEndCommandAgnostic) {
  cache::CacheEngine master_engine;
  cache::CacheEngine slave_engine;
  repl::SlaveReplicator replicator(&slave_engine);
  test::Require(replicator.EnqueueFrame(repl::Frame::Begin("test-session", true)), "begin session");
  const std::uint64_t now_us = 1'000'000;

  WriteString(master_engine, "key1", "value1", now_us);

  auto logs = master_engine.SlotForKey("key1").CopyLogsAfter(0, 10);
  test::Require(logs.size() == 1, "one log entry");

  repl::Frame frame =
      repl::Frame::Log("test-session", common::SlotForKey("key1"), std::move(logs[0]));
  auto decoded = repl::DecodeFrame(repl::EncodeFrame(frame));
  test::Require(decoded.has_value(), "frame decodes");
  test::Require(decoded->record.args.size() == 3, "decoded args count");
  test::RequireEqual(decoded->record.args[0], "SET", "decoded command name");

  test::Require(replicator.EnqueueFrame(*decoded), "replica applies wire log");
  RequireString(slave_engine, "key1", now_us, "value1");
}

CACHE_TEST(SlaveApplyUsesAbsoluteDeadlineAndSaturatedExpire) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("s", true)), "begin session");

  const std::uint64_t now_us = 1000;
  const std::size_t slot = common::SlotForKey("ttl");
  test::Require(
      slave.EnqueueFrame(repl::Frame::Log("s", slot, MakeRecord(1, {"SET", "ttl", "v"}, now_us))),
      "SET replay succeeds");
  test::Require(
      slave.EnqueueFrame(repl::Frame::Log("s", slot,
                                          MakeRecord(2, {"EXPIRE", "ttl", "1"}, now_us,
                                                     std::numeric_limits<std::uint64_t>::max()))),
      "saturated EXPIRE replay succeeds");

  RequireString(engine, "ttl", now_us, "v");
  RequireString(engine, "ttl", now_us + 2'000'000, "v");
  test::Require(slave.Positions()[slot].second == 2, "saturated expire advances seq");
}

CACHE_TEST(SlaveApplyAllCommandTypesViaDispatcher) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("s", true)), "begin session");
  const std::uint64_t now_us = 1'000'000;
  std::map<std::size_t, std::uint64_t> next_seq;

  auto apply = [&](std::vector<std::string> args, std::uint64_t ttl_us = 0) {
    const std::size_t slot = common::SlotForKey(args[1]);
    const std::uint64_t seq = ++next_seq[slot];
    const auto rec = MakeRecord(seq, std::move(args), now_us, ttl_us ? now_us + ttl_us : 0);
    test::Require(slave.EnqueueFrame(repl::Frame::Log("s", slot, rec)), "replay record applies");
    test::Require(slave.Positions()[slot].second == seq, "applied seq advances for record");
  };

  apply({"SET", "str_key", "str_val"});
  RequireString(engine, "str_key", now_us, "str_val");

  apply({"HSET", "hash_key", "field1", "val1"});
  auto hash_obj = test::GetObject(engine, "hash_key", now_us);
  test::Require(hash_obj.has_value() && hash_obj->Type() == cache::RedisObjectType::kHash,
                "HSET creates hash");
  const auto hash_val = hash_obj->Hash()->FindView(std::string_view("field1"));
  test::Require(hash_val.has_value() && *hash_val == "val1", "hash field value replays");

  apply({"SADD", "set_key", "member1"});
  auto set_obj = test::GetObject(engine, "set_key", now_us);
  test::Require(set_obj.has_value() && set_obj->Type() == cache::RedisObjectType::kSet,
                "SADD creates set");
  test::Require(set_obj->Set()->Contains(cache::PackedString("member1")), "set member replays");

  apply({"ZADD", "zset_key", "1.5", "member1"});
  auto zset_obj = test::GetObject(engine, "zset_key", now_us);
  test::Require(zset_obj.has_value() && zset_obj->Type() == cache::RedisObjectType::kZSet,
                "ZADD creates zset");
  const double* score = zset_obj->ZSet()->FindAs("member1");
  test::Require(score != nullptr && *score == 1.5, "zset score replays");

  apply({"DEL", "str_key"});
  test::Require(!test::GetObject(engine, "str_key", now_us).has_value(), "DEL removes key");

  apply({"EXPIRE", "hash_key", "300"}, 300'000'000);
  auto expired_hash = test::GetObject(engine, "hash_key", now_us);
  test::Require(expired_hash.has_value() && expired_hash->DeadlineUs() == now_us + 300'000'000,
                "EXPIRE sets TTL");
}

CACHE_TEST(SlaveAppliesSnapshotAtomicallyForCurrentSession) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("session-1", true)), "begin session");

  const std::size_t slot = common::SlotForKey("fresh");
  cache::ObjectMap map;
  map = map.Set(cache::PackedString("fresh"), cache::RedisObject::MakeString("snapshot"));
  std::string payload = repl::EncodeSnapshotPayload(map);

  test::Require(slave.EnqueueFrame(repl::Frame::Snapshot("session-1", slot, 12, payload)),
                "snapshot applies");
  RequireString(engine, "fresh", 1000, "snapshot");
  test::Require(slave.Positions()[slot].second == 12, "snapshot applies base seq");
  test::Require(test::ReadReplica(slave, {"GET", "fresh"}).type == test::ResponseType::kError,
                "snapshot waits for DONE before exposing slot to reads");

  test::Require(slave.EnqueueFrame(repl::Frame::Done("session-1", {{slot, 12}})), "DONE applies");
  test::RequireEqual(test::ReadReplica(slave, {"GET", "fresh"}).text, "snapshot",
                     "DONE makes synced snapshot slot readable");
}

CACHE_TEST(SlaveRejectsOldSessionFrames) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("current", true)), "begin session");

  const std::size_t slot = common::SlotForKey("k");
  test::Require(
      !slave.EnqueueFrame(repl::Frame::Log("old", slot, MakeRecord(1, {"SET", "k", "v"}))),
      "old session log rejected");
  test::Require(!test::GetObject(engine, "k", 1000).has_value(), "old session log ignored");
  test::Require(slave.Positions()[slot].second == 0, "old session does not advance seq");
}

CACHE_TEST(SlaveKeepsSlotOfflineAfterBadSnapshotPayload) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  const std::size_t slot = common::SlotForKey("k");
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("session-1", true)), "begin session");

  test::Require(!slave.EnqueueFrame(repl::Frame::Snapshot("session-1", slot, 3, "bad")),
                "bad snapshot rejected");
  test::Require(slave.Positions()[slot].second == std::numeric_limits<std::uint64_t>::max(),
                "bad snapshot requests resync");
  test::Require(slave.EnqueueFrame(repl::Frame::Done("session-1", {{slot, 0}})), "DONE applies");
  test::Require(test::ReadReplica(slave, {"GET", "k"}).type == test::ResponseType::kError,
                "slot stays offline even after DONE when resnapshot is pending");
}

CACHE_TEST(MasterRejectsObsoleteProtocolVersion) {
  cache::CacheEngine engine;
  repl::MasterReplicator master(&engine);
  const auto frames = master.Poll(repl::Frame::Hello("replica-a", 1, "", {}), 16);
  test::Require(frames.empty(), "master Poll rejects protocol version 1");
}

CACHE_TEST(MasterHelloStreamsLogsWhenBacklogAvailable) {
  cache::CacheEngine engine;
  WriteString(engine, "k", "v1", 100);
  WriteString(engine, "k", "v2", 200);
  const std::size_t slot = common::SlotForKey("k");

  repl::MasterReplicator master(&engine);
  auto first =
      master.Poll(repl::Frame::Hello("replica-a", repl::kProtocolVersion, "", {{slot, 0}}), 0);
  test::Require(!first.empty() && first[0].subcmd == repl::Subcmd::kBegin, "session established");
  const std::string session = first[0].session_id;

  auto resumed = master.Poll(
      repl::Frame::Hello("replica-a", repl::kProtocolVersion, session, {{slot, 1}}), 16);
  auto data = DataFrames(resumed);
  test::Require(data.size() == 1 && data[0].subcmd == repl::Subcmd::kLog,
                "available backlog streams LOG");
  test::RequireEqual(data[0].session_id, session, "session id attached");
  test::Require(data[0].record.seq == 2, "streams next log");
}

CACHE_TEST(MasterStreamsMultipleLogsForSlotWithinBudget) {
  cache::CacheEngine engine;
  WriteString(engine, "k", "v1", 100);
  WriteString(engine, "k", "v2", 200);
  WriteString(engine, "k", "v3", 300);

  repl::MasterReplicator master(&engine);
  const std::size_t slot = common::SlotForKey("k");
  auto frames =
      master.Poll(repl::Frame::Hello("replica-a", repl::kProtocolVersion, "", {{slot, 0}}), 16);
  auto data = DataFrames(frames);
  test::Require(data.size() == 3, "streams consecutive logs for one slot in one poll");
  for (const auto& frame : data) {
    test::Require(frame.subcmd == repl::Subcmd::kLog, "streams LOG frames");
    test::Require(frame.slot_id == slot, "streams one slot");
  }
  test::Require(data[0].record.seq == 1, "streams first log");
  test::Require(data[1].record.seq == 2, "streams second log");
  test::Require(data[2].record.seq == 3, "streams third log");
}

CACHE_TEST(MasterSlotCountBudgetReachesHighSlotLog) {
  cache::CacheEngine engine;
  const std::size_t small_budget = 1024;
  std::vector<std::string> low_slot_keys = FindKeysForSlotsBelow(small_budget);
  std::vector<std::pair<std::size_t, std::uint64_t>> positions;
  positions.reserve(small_budget + 1);
  for (const std::string& key : low_slot_keys) {
    WriteString(engine, key, "v1", 100);
    positions.push_back({common::SlotForKey(key), 0});
  }
  const std::string high_slot_key = FindKeyForSlotAtLeast(small_budget);
  const std::size_t high_slot = common::SlotForKey(high_slot_key);
  WriteString(engine, high_slot_key, "v1", 100);
  positions.push_back({high_slot, 0});

  repl::MasterReplicator master(&engine);
  auto first_batch = master.Poll(
      repl::Frame::Hello("replica-a", repl::kProtocolVersion, "", positions), small_budget);
  auto small_data = DataFrames(first_batch);
  test::Require(small_data.size() == small_budget, "small budget is consumed before high slot");
  for (const auto& frame : small_data) {
    test::Require(frame.slot_id != high_slot,
                  "fixed 1024 frame budget cannot reach this high slot");
  }

  for (auto& [slot_id, seq] : positions) {
    if (slot_id != high_slot) seq = 1;
  }
  auto second_batch = master.Poll(
      repl::Frame::Hello("replica-a", repl::kProtocolVersion, first_batch[0].session_id, positions),
      engine.SlotCount());
  auto high_data = DataFrames(second_batch);
  test::Require(high_data.size() == 1, "slot-count frame budget reaches high slot log");
  test::Require(high_data[0].subcmd == repl::Subcmd::kLog, "high slot emits LOG");
  test::Require(high_data[0].slot_id == high_slot, "emits the high slot log");
  test::Require(high_data[0].record.seq == 1, "emits the pending high slot seq");
}

CACHE_TEST(MasterHelloSnapshotsWhenBacklogMissing) {
  cache::CacheEngine engine;
  WriteString(engine, "k", "v1", 100);
  const std::size_t slot = common::SlotForKey("k");
  engine.SlotById(slot).AckLogsThrough(1);

  repl::MasterReplicator master(&engine);
  auto frames =
      master.Poll(repl::Frame::Hello("replica-a", repl::kProtocolVersion, "", {{slot, 0}}), 16);
  auto data = DataFrames(frames);
  test::Require(data.size() == 1 && data[0].subcmd == repl::Subcmd::kSnapshot,
                "missing backlog sends snapshot");
  test::RequireEqual(data[0].session_id, frames[0].session_id, "session id attached");
  test::Require(data[0].slot_id == slot, "snapshot slot");
}

CACHE_TEST(MasterAckCleanupUsesSlowestReplica) {
  cache::CacheEngine engine;
  WriteString(engine, "k", "v1", 100);
  WriteString(engine, "k", "v2", 200);
  const std::size_t slot = common::SlotForKey("k");

  repl::MasterReplicator master(&engine);
  const std::string fast =
      master.Poll(repl::Frame::Hello("fast", repl::kProtocolVersion, "", {{slot, 0}}), 0)[0]
          .session_id;
  const std::string slow =
      master.Poll(repl::Frame::Hello("slow", repl::kProtocolVersion, "", {{slot, 0}}), 0)[0]
          .session_id;

  master.Poll(repl::Frame::Hello("fast", repl::kProtocolVersion, fast, {{slot, 2}}), 16);
  master.Maintain();
  test::Require(!engine.SlotById(slot).CopyLogsAfter(0, 10).empty(),
                "slow replica keeps logs retained");

  master.Poll(repl::Frame::Hello("slow", repl::kProtocolVersion, slow, {{slot, 2}}), 16);
  master.Maintain();
  test::Require(engine.SlotById(slot).CopyLogsAfter(0, 10).empty(),
                "all replicas acked logs are removed");
}

CACHE_TEST(MasterBudgetPressureMarksLaggingSlotForSnapshot) {
  cache::CacheEngine engine;
  WriteString(engine, "k", "v1", 100);
  WriteString(engine, "k", "v2", 200);
  const std::size_t slot = common::SlotForKey("k");

  repl::MasterReplicator master(&engine);
  master.SetGlobalBinlogBudget(1);
  const std::string sid =
      master.Poll(repl::Frame::Hello("lagging", repl::kProtocolVersion, "", {{slot, 0}}), 0)[0]
          .session_id;
  master.Maintain();

  auto frames =
      master.Poll(repl::Frame::Hello("lagging", repl::kProtocolVersion, sid, {{slot, 0}}), 16);
  auto data = DataFrames(frames);
  test::Require(!data.empty() && data[0].subcmd == repl::Subcmd::kSnapshot,
                "lagging slot resyncs by snapshot");
}

CACHE_TEST(ReplicationLinkBuildsHelloFromSlaveState) {
  cache::CacheEngine engine;
  repl::SlaveReplicator slave(&engine);
  test::Require(slave.EnqueueFrame(repl::Frame::Begin("old-session", true)), "begin session");

  repl::Frame hello = repl::Frame::Hello("replica-a", repl::kProtocolVersion,
                                         slave.CurrentSessionId(), slave.Positions());

  test::Require(hello.subcmd == repl::Subcmd::kHello, "builds HELLO");
  test::RequireEqual(hello.replica_id, "replica-a", "replica id");
  test::RequireEqual(hello.session_id, "old-session", "previous session");
  test::Require(hello.slot_positions.size() == engine.SlotCount(), "reports every slot");
}

CACHE_TEST(MasterHelloTreatsInitialEmptyBacklogSlotAsCaughtUp) {
  cache::CacheEngine engine;
  repl::MasterReplicator master(&engine);
  const std::size_t slot = common::SlotForKey("empty-slot-key");

  auto frames = master.Poll(
      repl::Frame::Hello("replica-a", repl::kProtocolVersion, "", {{slot, 0}}), engine.SlotCount());
  test::Require(!frames[0].session_id.empty(), "initial hello creates an epoch-qualified session");
  auto data = DataFrames(frames);
  for (const repl::Frame& frame : data) {
    test::Require(frame.slot_id != slot, "initially empty slot needs no snapshot or log frame");
  }
}

CACHE_TEST(MasterHelloReusesOrResetsSession) {
  cache::CacheEngine engine;
  WriteString(engine, "k", "v1", 100);
  const std::size_t slot = common::SlotForKey("k");

  repl::MasterReplicator master(&engine);
  auto first =
      master.Poll(repl::Frame::Hello("replica-a", repl::kProtocolVersion, "", {{slot, 0}}), 0);
  test::Require(first[0].reset, "initial poll resets session");
  const std::string first_session = first[0].session_id;

  auto resumed = master.Poll(
      repl::Frame::Hello("replica-a", repl::kProtocolVersion, first_session, {{slot, 1}}), 0);
  test::Require(!resumed[0].reset, "matching previous session does not reset");
  test::RequireEqual(resumed[0].session_id, first_session, "matching previous session resumes");

  auto replaced = master.Poll(
      repl::Frame::Hello("replica-a", repl::kProtocolVersion, "stale-session", {{slot, 0}}), 0);
  test::Require(replaced[0].reset, "stale previous session triggers reset");
  test::Require(replaced[0].session_id != first_session, "stale previous session starts new id");
}

CACHE_TEST(ReplicaConvergesAfterInitialEmptyPoll) {
  cache::CacheEngine master_engine;
  cache::CacheEngine replica_engine;
  repl::MasterReplicator master(&master_engine);
  repl::SlaveReplicator replica(&replica_engine);

  auto initial = master.Poll(repl::Frame::Hello("replica-a", repl::kProtocolVersion,
                                                replica.CurrentSessionId(), replica.Positions()),
                             master_engine.SlotCount());
  test::Require(DataFrames(initial).empty(), "empty initial poll has no data frames");
  ApplyBatch(replica, initial);
  test::Require(!replica.CurrentSessionId().empty(), "initial empty poll establishes session");

  WriteString(master_engine, "k4", "100", 1000);
  command::CommandDispatcher dispatcher;
  (void)test::Exec(dispatcher, master_engine, 1000, {"INCR", "k4"});
  (void)test::Exec(dispatcher, master_engine, 1000, {"INCRBY", "k4", "10"});

  for (int poll = 0; poll < 3; ++poll) {
    auto batch = master.Poll(repl::Frame::Hello("replica-a", repl::kProtocolVersion,
                                                replica.CurrentSessionId(), replica.Positions()),
                             master_engine.SlotCount());
    ApplyBatch(replica, batch);
  }

  RequireString(replica_engine, "k4", 1000, "111");
  test::RequireEqual(test::ReadReplica(replica, {"GET", "k4"}).text, "111",
                     "replica serves converged value");
}

CACHE_TEST(MasterTwoReplicasEventuallyReceiveSameLog) {
  cache::CacheEngine master_engine;
  cache::CacheEngine replica_a_engine;
  cache::CacheEngine replica_b_engine;
  repl::MasterReplicator master(&master_engine);
  repl::SlaveReplicator replica_a(&replica_a_engine);
  repl::SlaveReplicator replica_b(&replica_b_engine);

  ApplyBatch(
      replica_a,
      master.Poll(repl::Frame::Hello("a", repl::kProtocolVersion, "", replica_a.Positions()), 16));
  ApplyBatch(
      replica_b,
      master.Poll(repl::Frame::Hello("b", repl::kProtocolVersion, "", replica_b.Positions()), 16));

  WriteString(master_engine, "k", "v", 1000);

  ApplyBatch(replica_a,
             master.Poll(repl::Frame::Hello("a", repl::kProtocolVersion,
                                            replica_a.CurrentSessionId(), replica_a.Positions()),
                         16));
  ApplyBatch(replica_b,
             master.Poll(repl::Frame::Hello("b", repl::kProtocolVersion,
                                            replica_b.CurrentSessionId(), replica_b.Positions()),
                         16));

  RequireString(replica_a_engine, "k", 1000, "v");
  RequireString(replica_b_engine, "k", 1000, "v");
}

CACHE_TEST(MasterResetClearsOmittedPreviouslySyncedSlots) {
  cache::CacheEngine master_engine;
  WriteString(master_engine, "k", "v1", 100);
  const std::size_t slot = common::SlotForKey("k");
  master_engine.SlotById(slot).AckLogsThrough(1);

  repl::MasterReplicator master(&master_engine);
  const std::string s1 =
      master.Poll(repl::Frame::Hello("replica-r", repl::kProtocolVersion, "", {{slot, 0}}), 0)[0]
          .session_id;
  // Acknowledge slot at seq 1 in session 1.
  master.Poll(repl::Frame::Hello("replica-r", repl::kProtocolVersion, s1, {{slot, 1}}), 16);

  // Reconnect with empty session and omitted slot_positions (triggers reset=true).
  auto frames = master.Poll(repl::Frame::Hello("replica-r", repl::kProtocolVersion, "", {}), 16);
  bool saw_snapshot = false;
  for (const auto& f : frames) {
    if (f.subcmd == repl::Subcmd::kSnapshot && f.slot_id == slot) saw_snapshot = true;
  }
  test::Require(saw_snapshot, "reset session resends snapshot for omitted previously-synced slot");
}

namespace {

bool MakeNonBlockingSocketPair(int fds[2], int buf_bytes = 0) {
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return false;
  if (conn_util::SetNonBlocking(fds[0]) != 0 || conn_util::SetNonBlocking(fds[1]) != 0) {
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  if (buf_bytes > 0) {
    (void)::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &buf_bytes, sizeof(buf_bytes));
    (void)::setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &buf_bytes, sizeof(buf_bytes));
  }
  return true;
}

bool ReadAllUntilEof(int fd, std::chrono::milliseconds timeout, std::string* out) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  char buf[16 * 1024];
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return false;
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    pollfd pfd{fd, POLLIN, 0};
    const int prc = ::poll(&pfd, 1, static_cast<int>(std::max<std::int64_t>(1, rem_ms)));
    if (prc < 0 && errno == EINTR) continue;
    if (prc <= 0) return false;
    for (;;) {
      const ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n > 0) {
        out->append(buf, static_cast<std::size_t>(n));
        continue;
      }
      if (n == 0) return true;
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      return false;
    }
  }
}

bool WaitForPeerClose(int fd, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return false;
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    pollfd pfd{fd, POLLHUP, 0};
    const int prc = ::poll(&pfd, 1, static_cast<int>(std::clamp<std::int64_t>(rem_ms, 1, 50)));
    if (prc < 0 && errno == EINTR) continue;
    if (prc < 0) return false;
    if (prc > 0 && (static_cast<unsigned short>(pfd.revents) &
                    static_cast<unsigned short>(POLLHUP | POLLERR)) != 0) {
      return true;
    }
  }
}

}  // namespace

CACHE_TEST(MasterReplicationWorkerIsolatesSlowReplicaAndEvictsOnStall) {
  cache::CacheEngine master_engine;
  const std::string big_val(std::size_t{512} * 1024, 'S');
  WriteString(master_engine, "mw:big1", big_val, 100);
  WriteString(master_engine, "mw:big2", big_val, 101);
  WriteString(master_engine, "mw:big3", big_val, 102);
  WriteString(master_engine, "mw:marker", "ready", 103);

  repl::MasterReplicator master(&master_engine);
  master.SetGlobalBinlogBudget(0);

  repl::MasterReplicationWorker worker(&master,
                                       repl::MasterReplicationWorker::Options{
                                           .max_pending_requests = 8,
                                           .max_active_streams = 4,
                                           .max_poll_frames = 4096,
                                           .write_slice_bytes = std::size_t{16} * 1024,
                                           .write_poll_timeout_ms = 25,
                                           .write_stall_timeout = std::chrono::milliseconds(250)});
  test::Require(worker.Valid(), "MasterReplicationWorker initializes notifier");
  worker.Start();

  int slow_fds[2] = {-1, -1};
  int fast_fds[2] = {-1, -1};
  test::Require(MakeNonBlockingSocketPair(slow_fds, 8192), "create slow socketpair");
  test::Require(MakeNonBlockingSocketPair(fast_fds), "create fast socketpair");

  // Enqueue stalled replica that never reads from slow_fds[1].
  worker.Enqueue(slow_fds[0], repl::Frame::Hello("slow-rep", repl::kProtocolVersion, "", {}),
                 "+PONG\r\n");

  // Enqueue healthy replica behind the stalled one with pending pipelined reply.
  worker.Enqueue(fast_fds[0], repl::Frame::Hello("fast-rep", repl::kProtocolVersion, "", {}),
                 "+OK\r\n");

  std::string fast_wire;
  const bool fast_done = ReadAllUntilEof(fast_fds[1], std::chrono::seconds(5), &fast_wire);
  ::close(fast_fds[1]);
  test::Require(fast_done, "healthy replica completes without HOL blocking by slow replica");
  test::Require(fast_wire.starts_with("+OK\r\n"), "pending_out is flushed ahead of repl frames");

  protocol::RespCodec codec(repl::kMaxReplStreamBytes, repl::kMaxReplStreamBytes,
                            repl::kMaxReplWireElements);
  test::Require(codec.AppendBytes(std::string_view(fast_wire).substr(5)), "feed repl wire frames");
  cache::CacheEngine replica_engine;
  repl::SlaveReplicator replica(&replica_engine);
  std::vector<std::string_view> args;
  bool saw_done = false;
  while (codec.NextCommandViews(&args)) {
    const auto frame = repl::DecodeFrame(args);
    test::Require(frame.has_value(), "decode streamed repl frame");
    if (frame->subcmd == repl::Subcmd::kDone) saw_done = true;
    test::Require(replica.EnqueueFrame(*frame), "apply streamed repl frame");
  }
  test::Require(!codec.HasProtocolError() && saw_done, "fast replica received complete batch");
  RequireString(replica_engine, "mw:marker", 200, "ready");

  // Stalled replica must be evicted after write_stall_timeout without reading its receive buffer.
  const bool evicted = WaitForPeerClose(slow_fds[1], std::chrono::seconds(5));
  std::string slow_partial;
  if (evicted) (void)ReadAllUntilEof(slow_fds[1], std::chrono::seconds(2), &slow_partial);
  ::close(slow_fds[1]);
  test::Require(evicted, "stalled replica stream is evicted after write_stall_timeout");
  test::Require(slow_partial.size() < fast_wire.size(),
                "evicted slow replica did not receive full payload");

  worker.Stop();
}

CACHE_TEST(MasterReplicationWorkerEnforcesPendingLimitAndClosesFdsOnStop) {
  cache::CacheEngine master_engine;
  repl::MasterReplicator master(&master_engine);

  // Do not call Start() so queued fds remain pending deterministically.
  repl::MasterReplicationWorker worker(
      &master, repl::MasterReplicationWorker::Options{.max_pending_requests = 1});
  test::Require(worker.Valid(), "MasterReplicationWorker initializes notifier");

  int queued_fds[2] = {-1, -1};
  int overflow_fds[2] = {-1, -1};
  int after_stop_fds[2] = {-1, -1};
  test::Require(MakeNonBlockingSocketPair(queued_fds), "create queued socketpair");
  test::Require(MakeNonBlockingSocketPair(overflow_fds), "create overflow socketpair");
  test::Require(MakeNonBlockingSocketPair(after_stop_fds), "create after-stop socketpair");

  worker.Enqueue(queued_fds[0], repl::Frame::Hello("r1", repl::kProtocolVersion, "", {}), "");
  worker.Enqueue(overflow_fds[0], repl::Frame::Hello("r2", repl::kProtocolVersion, "", {}), "");

  std::string drained;
  const bool overflow_closed =
      ReadAllUntilEof(overflow_fds[1], std::chrono::seconds(2), &drained) && drained.empty();
  ::close(overflow_fds[1]);
  test::Require(overflow_closed, "overflow Enqueue closes rejected fd immediately");

  worker.Stop();
  drained.clear();
  const bool queued_closed =
      ReadAllUntilEof(queued_fds[1], std::chrono::seconds(2), &drained) && drained.empty();
  ::close(queued_fds[1]);
  test::Require(queued_closed, "Stop() drains and closes queued fds");

  worker.Enqueue(after_stop_fds[0], repl::Frame::Hello("r3", repl::kProtocolVersion, "", {}), "");
  drained.clear();
  const bool post_stop_closed =
      ReadAllUntilEof(after_stop_fds[1], std::chrono::seconds(2), &drained) && drained.empty();
  ::close(after_stop_fds[1]);
  test::Require(post_stop_closed, "Enqueue after Stop() closes fd immediately");
}
