#include <limits>
#include <set>

#include "cache/cache_engine.h"
#include "command/command_dispatcher.h"
#include "common/hash.h"
#include "repl/master_replicator.h"
#include "repl/repl_frame.h"
#include "repl/slave_replicator.h"
#include "resp_test_utils.h"
#include "test_harness.h"

namespace {
using test::ReadReplica;

test::Response Run(command::CommandDispatcher& dispatcher, cache::CacheEngine& engine,
                   std::initializer_list<std::string_view> args, std::uint64_t now = 1'000'000) {
  return test::Exec(dispatcher, engine, now, args);
}

CACHE_TEST(ReplicationWirePreservesPrimaryTimeAndDeadline) {
  cache::BinlogRecord record;
  record.seq = 1;
  record.args = {"SET", "k", "v"};
  record.written_at_us = 1'000'000;
  record.deadline_us = 2'000'000;
  auto decoded = repl::DecodeFrame(repl::EncodeFrame(repl::Frame::Log("s", 1, record)));
  test::Require(decoded.has_value(), "log frame decoded");
  test::Require(
      decoded->record.written_at_us == 1'000'000 && decoded->record.deadline_us == 2'000'000,
      "wire must preserve the primary time domain");
}

void Poll(repl::MasterReplicator& master, repl::SlaveReplicator& replica,
          std::size_t limit = 4096) {
  auto hello = repl::Frame::Hello("replica", repl::kProtocolVersion, replica.CurrentSessionId(),
                                  replica.Positions());
  auto frames = master.Poll(hello, limit);
  test::Require(!frames.empty(), "every poll has a control response");
  for (const auto& frame : frames) {
    auto decoded = repl::DecodeFrame(repl::EncodeFrame(frame));
    test::Require(decoded && replica.EnqueueFrame(*decoded),
                  "a complete batch applies through the wire codec");
  }
}
}  // namespace

CACHE_TEST(SpopLogsTheMembersActuallyRemoved) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  Run(dispatcher, engine, {"SADD", "s", "a", "b", "c"});
  auto removed = Run(dispatcher, engine, {"SPOP", "s"});
  auto logs = engine.CopySlotLogsAfter(common::SlotForKey("s"), 1, 10);
  test::Require(logs.size() == 1, "one committed removal");
  test::Require(logs[0].args == std::vector<std::string>{"SREM", "s", removed.text},
                "replication removes the selected member without another random choice");
}

CACHE_TEST(ReplicaRejectsNonDeterministicSpopLogFrame) {
  for (std::string_view spop_cmd : {"SPOP", "spop"}) {
    cache::CacheEngine target;
    repl::SlaveReplicator replica(&target);
    const auto slot = common::SlotForKey("s");
    test::Require(replica.EnqueueFrame(repl::Frame::Begin("sess", true)), "begin session");

    cache::BinlogRecord sadd;
    sadd.seq = 1;
    sadd.written_at_us = 1'000'000;
    sadd.args = {"SADD", "s", "a", "b", "c"};
    test::Require(replica.EnqueueFrame(repl::Frame::Log("sess", slot, sadd)), "apply SADD log");
    test::Require(replica.EnqueueFrame(repl::Frame::Done("sess", {{slot, 1}})), "slot online");

    cache::BinlogRecord spop;
    spop.seq = 2;
    spop.written_at_us = 1'000'001;
    spop.args = {std::string(spop_cmd), "s"};
    test::Require(!replica.EnqueueFrame(repl::Frame::Log("sess", slot, spop)),
                  "replica must reject non-deterministic SPOP log frames");

    test::Require(ReadReplica(replica, {"SCARD", "s"}).type == test::ResponseType::kError,
                  "rejected slot drops offline and refuses reads until resnapshot");
    const auto positions = replica.Positions();
    test::Require(positions[slot].second == std::numeric_limits<std::uint64_t>::max(),
                  "rejected slot requests a snapshot");
    const auto obj = test::GetObject(target, "s", 1'000'002);
    test::Require(obj && obj->Set() && obj->Set()->Size() == 3,
                  "rejected SPOP leaves replica set state untouched");
  }
}

CACHE_TEST(HdelLastFieldCommitsOnce) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  Run(dispatcher, engine, {"HSET", "h", "f", "v"});
  auto response = Run(dispatcher, engine, {"HDEL", "h", "f"});
  test::Require(response.integer == 1, "one field removed");
  test::Require(!test::GetObject(engine, "h", 1'000'000), "empty hash deleted");
  test::Require(engine.SlotPublishedSeq(common::SlotForKey("h")) == 2,
                "removal and deletion are a single atomic write");
}

CACHE_TEST(DelayedReplicaReplayDoesNotRestartTtl) {
  cache::CacheEngine source, target;
  command::CommandDispatcher dispatcher;
  repl::SlaveReplicator replica(&target);
  Run(dispatcher, source, {"SET", "ttl", "v", "EX", "1"});
  const auto slot = common::SlotForKey("ttl");
  test::Require(replica.EnqueueFrame(repl::Frame::Begin("s", true)), "begin session");
  for (const auto& record : source.CopySlotLogsAfter(slot, 0, 10)) {
    test::Require(replica.EnqueueFrame(repl::Frame::Log("s", slot, record)), "apply log");
  }
  test::Require(!test::GetObject(target, "ttl", 3'000'000),
                "replica must not resurrect expired data");
}

CACHE_TEST(BudgetPressureActuallyReclaimsLogs) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  Run(dispatcher, engine, {"SET", "budget", "value"});
  repl::MasterReplicator master(&engine);
  master.SetGlobalBinlogBudget(1);
  master.Maintain();
  test::Require(engine.SlotRetainedLogBytes(common::SlotForKey("budget")) <= 1,
                "budget must reclaim bytes even with no replicas");
}

CACHE_TEST(EmptyReplicationPollMakesSlotsReadable) {
  cache::CacheEngine source, target;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);
  Poll(master, replica, 10);
  test::Require(
      ReadReplica(replica, {"GET", "empty-slot-key"}).type == test::ResponseType::kNullBulkString,
      "empty slots complete synchronization");
}

CACHE_TEST(ReplicaReadPolicyChecksAllKeysAndActualScanSlots) {
  cache::CacheEngine target;
  repl::SlaveReplicator replica(&target);
  replica.EnqueueFrame(repl::Frame::Begin("s", true));
  cache::BinlogRecord record;
  record.seq = 1;
  record.args = {"SET", "ready", "v"};
  const auto slot = common::SlotForKey("ready");
  replica.EnqueueFrame(repl::Frame::Log("s", slot, record));
  replica.EnqueueFrame(repl::Frame::Done("s", {{slot, 1}}));
  test::Require(
      ReadReplica(replica, {"GET", "ready"}, 1'000'000, false).type == test::ResponseType::kError,
      "disabled reads are rejected");
  test::Require(
      ReadReplica(replica, {"MGET", "ready", "offline"}).type == test::ResponseType::kError,
      "every MGET slot must be ready");
  test::Require(
      ReadReplica(replica, {"EXISTS", "ready", "offline"}).type == test::ResponseType::kError,
      "every EXISTS slot must be ready");
  const std::string slot_str = std::to_string(slot);
  const auto scan = ReadReplica(replica, {"SCAN", slot_str, "COUNT", "1"});
  test::Require(scan.type == test::ResponseType::kArray && scan.elements[1].elements.size() == 1,
                "SCAN validates visited slots, not a hash of its cursor");
  test::Require(ReadReplica(replica, {"SET", "ready", "bad"}).type == test::ResponseType::kError,
                "writes remain disabled");
}

CACHE_TEST(ReplicaResumesAfterBudgetEvictionAndPrimaryReplacement) {
  cache::CacheEngine source, replacement, target;
  command::CommandDispatcher dispatcher;
  repl::MasterReplicator master(&source), next_master(&replacement);
  repl::SlaveReplicator replica(&target);
  Run(dispatcher, source, {"SET", "k", "old"});
  Poll(master, replica);
  test::RequireEqual(ReadReplica(replica, {"GET", "k"}).text, "old", "initial sync");
  Run(dispatcher, source, {"SET", "k", "updated"});
  master.SetGlobalBinlogBudget(0);
  master.Maintain();
  Poll(master, replica);
  test::RequireEqual(ReadReplica(replica, {"GET", "k"}).text, "updated", "missing logs resnapshot");
  Run(dispatcher, replacement, {"SET", "k", "replacement"});
  Poll(next_master, replica);
  test::RequireEqual(ReadReplica(replica, {"GET", "k"}).text, "replacement",
                     "new source epoch resets old positions");
}

CACHE_TEST(DelayedReplayPreservesExpiryExtensionAndDoesNotRelog) {
  cache::CacheEngine source, target;
  command::CommandDispatcher dispatcher;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);
  Run(dispatcher, source, {"HSET", "h", "a", "1"}, 1'000'000);
  Run(dispatcher, source, {"EXPIRE", "h", "1"}, 1'000'000);
  Run(dispatcher, source, {"HSET", "h", "b", "2"}, 1'500'000);
  Run(dispatcher, source, {"EXPIRE", "h", "100"}, 1'500'000);
  Poll(master, replica);
  auto reply = ReadReplica(replica, {"HLEN", "h"}, 3'000'000);
  test::Require(reply.type == test::ResponseType::kInteger && reply.integer == 2,
                "replay uses primary write time even when old TTL has elapsed locally");
  test::Require(target.SlotRetainedLogBytes(common::SlotForKey("h")) == 0,
                "replica never generates local logs");
}

CACHE_TEST(PrimaryExpiryDeletionDoesNotResurrectReplicaValue) {
  cache::CacheEngine source, target;
  command::CommandDispatcher dispatcher;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);
  Run(dispatcher, source, {"SET", "ttl", "v", "EX", "1"});
  Poll(master, replica);
  test::Require(source.DeleteExpiredInSlot(common::SlotForKey("ttl"), 1, 3'000'000) == 1,
                "primary physically expires the value");
  Poll(master, replica);
  test::Require(
      ReadReplica(replica, {"GET", "ttl"}, 3'000'000).type == test::ResponseType::kNullBulkString,
      "expiry DEL must remove the replica value, not clear its TTL");
  test::Require(target.SnapshotSlot(common::SlotForKey("ttl")).map.Size() == 0,
                "primary expiry also releases replica storage");
}

CACHE_TEST(ReplicationBatchRotatesPastBusySlots) {
  cache::CacheEngine source, target;
  command::CommandDispatcher dispatcher;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);
  std::string hot = "hot", cold = "cold";
  if (common::SlotForKey(hot) > common::SlotForKey(cold)) std::swap(hot, cold);
  Run(dispatcher, source, {"SET", hot, "1"});
  Run(dispatcher, source, {"SET", cold, "cold-value"});
  Poll(master, replica, 1);
  Run(dispatcher, source, {"INCR", hot});
  Poll(master, replica, 1);
  test::RequireEqual(ReadReplica(replica, {"GET", cold}).text, "cold-value",
                     "a hot lower slot cannot starve later slots");
}

CACHE_TEST(InterruptedBatchResumesWithoutExposingPartialSlot) {
  cache::CacheEngine source, target;
  command::CommandDispatcher dispatcher;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);
  Run(dispatcher, source, {"SET", "k", "1"});
  Run(dispatcher, source, {"INCR", "k"});
  auto frames = master.Poll(
      repl::Frame::Hello("replica", repl::kProtocolVersion, "", replica.Positions()), 1);
  test::Require(frames.size() == 3, "one log between BEGIN and DONE");
  test::Require(replica.EnqueueFrame(frames[0]) && replica.EnqueueFrame(frames[1]),
                "partial batch applies");
  test::Require(ReadReplica(replica, {"GET", "k"}).type == test::ResponseType::kError,
                "no readiness before completion");
  Poll(master, replica);
  test::RequireEqual(ReadReplica(replica, {"GET", "k"}).text, "2",
                     "resume uses applied progress, not last attempted send");
}

CACHE_TEST(SnapshotPreservesObjectsNeededByAnInFlightExpiryExtension) {
  cache::CacheEngine source, target;
  command::CommandDispatcher dispatcher;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);
  Run(dispatcher, source, {"SET", "ttl", "v", "EX", "1"}, 1'000'000);
  master.SetGlobalBinlogBudget(0);
  master.Maintain();
  Poll(master, replica);
  // Restore positive budget so the post-snapshot expiry extension replicates via LOG.
  master.SetGlobalBinlogBudget(std::size_t{64} * 1024 * 1024);
  // This request started before expiry but commits after the snapshot.
  Run(dispatcher, source, {"EXPIRE", "ttl", "100"}, 1'500'000);
  auto post_snap = master.Poll(repl::Frame::Hello("replica", repl::kProtocolVersion,
                                                  replica.CurrentSessionId(), replica.Positions()),
                               4096);
  bool saw_expire_log = false;
  for (const auto& frame : post_snap) {
    if (frame.subcmd == repl::Subcmd::kLog) saw_expire_log = true;
    test::Require(replica.EnqueueFrame(frame), "replica applies post-snapshot expiry log");
  }
  test::Require(saw_expire_log, "expiry extension after snapshot replicates incrementally");
  test::Require(test::GetObject(source, "ttl", 3'000'000).has_value(),
                "primary extended the deadline");
  test::RequireEqual(ReadReplica(replica, {"GET", "ttl"}, 3'000'000).text, "v",
                     "snapshot must preserve prerequisites for later committed logs");
}

CACHE_TEST(ReplicationSnapshotBatchHasByteBudgetAndResumes) {
  cache::CacheEngine source, target;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);
  std::set<std::size_t> slots;
  std::vector<std::string> keys;
  const std::string value(std::size_t{1024} * 1024, 'x');
  for (int i = 0; keys.size() < 20; ++i) {
    const auto key = "batch:" + std::to_string(i);
    if (!slots.insert(common::SlotForKey(key)).second) continue;
    source.SetPlainString(key, value, 1'000'000);
    keys.push_back(key);
  }
  master.SetGlobalBinlogBudget(0);
  master.Maintain();

  auto send = [&](const std::vector<repl::Frame>& frames) {
    for (const auto& frame : frames) {
      test::Require(replica.EnqueueFrame(frame), "replica accepts bounded batch");
    }
  };
  auto hello = repl::Frame::Hello("replica", repl::kProtocolVersion, replica.CurrentSessionId(),
                                  replica.Positions());
  auto first = master.Poll(hello, 4096);
  std::size_t payload_bytes = 0, snapshots = 0;
  for (const auto& frame : first) {
    if (frame.subcmd == repl::Subcmd::kSnapshot) {
      payload_bytes += frame.snapshot_payload.size();
      ++snapshots;
    }
  }
  test::Require(snapshots > 0 && snapshots < keys.size(),
                "one poll must not retain every large snapshot");
  test::Require(payload_bytes <= std::size_t{16} * 1024 * 1024,
                "batch payload stays within the fixed byte budget");
  send(first);
  hello = repl::Frame::Hello("replica", repl::kProtocolVersion, replica.CurrentSessionId(),
                             replica.Positions());
  send(master.Poll(hello, 4096));
  for (const auto& key : keys) {
    auto read = ReadReplica(replica, {"GET", key});
    test::Require(read.type == test::ResponseType::kBulkString && read.text == value,
                  "later poll completes every snapshot");
  }
}

CACHE_TEST(ReplicationLogBatchHasByteBudgetAndResumes) {
  cache::CacheEngine source, target;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);
  const std::string value(std::size_t{1024} * 1024, 'y');
  for (int i = 0; i < 20; ++i) {
    source.SetPlainString("repeated", value, 1'000'000);
  }
  auto hello = repl::Frame::Hello("replica", repl::kProtocolVersion, replica.CurrentSessionId(),
                                  replica.Positions());
  auto first = master.Poll(hello, 4096);
  std::size_t logs = 0, bytes = 0;
  for (const auto& frame : first) {
    if (frame.subcmd == repl::Subcmd::kLog) {
      ++logs;
      bytes += cache::EstimateBinlogRecordBytes(frame.record);
    }
    test::Require(replica.EnqueueFrame(frame), "replica applies first log batch");
  }
  test::Require(logs > 0 && logs < 20 && bytes <= std::size_t{16} * 1024 * 1024,
                "one poll must bound large log records");
  hello = repl::Frame::Hello("replica", repl::kProtocolVersion, replica.CurrentSessionId(),
                             replica.Positions());
  for (const auto& frame : master.Poll(hello, 4096)) {
    test::Require(replica.EnqueueFrame(frame), "replica applies remaining logs");
  }
  auto read = ReadReplica(replica, {"GET", "repeated"});
  test::Require(read.type == test::ResponseType::kBulkString && read.text == value,
                "later poll completes the write sequence");
}

CACHE_TEST(CollectionSnapshotFollowedByPromotingIncrementalWrites) {
  cache::CacheEngine source, target;
  command::CommandDispatcher dispatcher;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);
  Run(dispatcher, source, {"HSET", "h", "original", "1"});
  Run(dispatcher, source, {"SADD", "s", "original"});
  Run(dispatcher, source, {"ZADD", "z", "1", "original"});
  master.SetGlobalBinlogBudget(0);
  master.Maintain();
  Poll(master, replica);
  master.SetGlobalBinlogBudget(std::size_t{64} * 1024 * 1024);

  const std::string large(5000, 'x');
  Run(dispatcher, source, {"HSET", "h", "new", "replaced", "new", large});
  Run(dispatcher, source, {"SADD", "s", "original", large, large});
  Run(dispatcher, source, {"ZADD", "z", "2", large});
  auto inc_frames = master.Poll(repl::Frame::Hello("replica", repl::kProtocolVersion,
                                                   replica.CurrentSessionId(), replica.Positions()),
                                4096);
  std::size_t inc_logs = 0;
  for (const auto& frame : inc_frames) {
    if (frame.subcmd == repl::Subcmd::kLog) ++inc_logs;
    test::Require(replica.EnqueueFrame(frame), "replica applies incremental collection write");
  }
  test::Require(inc_logs == 3, "post-snapshot collection mutations replicate via LOG frames");
  auto read = [&](std::initializer_list<std::string_view> args) {
    return ReadReplica(replica, args);
  };
  auto hash = read({"HMGET", "h", "original", "new"});
  test::Require(hash.type == test::ResponseType::kArray && hash.elements.size() == 2 &&
                    hash.elements[0].text == "1" && hash.elements[1].text == large,
                "snapshot fields and last incremental value survive promotion");
  auto set = read({"SMEMBERS", "s"});
  test::Require(set.type == test::ResponseType::kArray && set.elements.size() == 2,
                "incremental SADD keeps both unique members");
  const bool has_both = (set.elements[0].text == "original" && set.elements[1].text == large) ||
                        (set.elements[0].text == large && set.elements[1].text == "original");
  test::Require(has_both, "incremental SADD preserves both unique members");
  test::Require(read({"ZCARD", "z"}).integer == 2 && read({"ZSCORE", "z", large}).text == "2",
                "incremental ZADD retains the snapshot member and the new score");
}

CACHE_TEST(MasterZeroBinlogBudgetDisablesWriteLoggingImmediately) {
  cache::CacheEngine source, target;
  command::CommandDispatcher dispatcher;
  repl::MasterReplicator master(&source);
  repl::SlaveReplicator replica(&target);

  Run(dispatcher, source, {"SET", "k0", "initial"});
  test::Require(source.SlotRetainedLogBytes(common::SlotForKey("k0")) > 0,
                "default budget retains write logs before setting budget to zero");

  master.SetGlobalBinlogBudget(0);
  test::Require(source.SlotRetainedLogBytes(common::SlotForKey("k0")) == 0,
                "setting zero budget immediately clears existing binlog");

  // Writes under budget=0 must not allocate or retain binlog even without Maintain().
  Run(dispatcher, source, {"SET", "k1", "value-one"});
  Run(dispatcher, source, {"HSET", "h1", "f1", "v1"});
  Run(dispatcher, source, {"SADD", "s1", "m1"});
  Run(dispatcher, source, {"EXPIRE", "k1", "60"});
  test::Require(source.SlotRetainedLogBytes(common::SlotForKey("k1")) == 0 &&
                    source.SlotRetainedLogBytes(common::SlotForKey("h1")) == 0 &&
                    source.SlotRetainedLogBytes(common::SlotForKey("s1")) == 0,
                "zero budget skips binlog construction on writes without Maintain()");
  test::Require(source.SlotPublishedSeq(common::SlotForKey("k1")) > 0,
                "published_seq still advances when binlog is disabled");

  // Replicas still converge via slot snapshots under budget=0.
  Run(dispatcher, source, {"ZADD", "zinf", "-inf", "lo", "+inf", "hi", "1e-320", "sub"});
  Poll(master, replica);
  test::RequireEqual(ReadReplica(replica, {"GET", "k0"}).text, "initial",
                     "pre-existing key syncs via snapshot");
  test::RequireEqual(ReadReplica(replica, {"GET", "k1"}).text, "value-one",
                     "post-zero-budget write syncs via snapshot");
  test::RequireEqual(ReadReplica(replica, {"HGET", "h1", "f1"}).text, "v1",
                     "hash write syncs via snapshot");
  test::RequireEqual(ReadReplica(replica, {"ZSCORE", "zinf", "lo"}).text, "-inf",
                     "zset -inf survives snapshot replication");
  test::RequireEqual(ReadReplica(replica, {"ZSCORE", "zinf", "hi"}).text, "inf",
                     "zset +inf survives snapshot replication");

  // Restoring a positive budget re-enables incremental log generation.
  master.SetGlobalBinlogBudget(std::size_t{64} * 1024 * 1024);
  Run(dispatcher, source, {"SET", "k1", "value-two"});
  test::Require(source.SlotRetainedLogBytes(common::SlotForKey("k1")) > 0,
                "restoring positive budget resumes binlog retention");
  auto frames = master.Poll(repl::Frame::Hello("replica", repl::kProtocolVersion,
                                               replica.CurrentSessionId(), replica.Positions()),
                            4096);
  bool saw_log = false;
  for (const auto& frame : frames) {
    if (frame.subcmd == repl::Subcmd::kLog) saw_log = true;
    test::Require(replica.EnqueueFrame(frame), "replica applies restored incremental log");
  }
  test::Require(saw_log, "restored positive budget replicates via incremental LOG frame");
  test::RequireEqual(ReadReplica(replica, {"GET", "k1"}).text, "value-two",
                     "replica sees restored incremental update");
}
