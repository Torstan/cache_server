#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "test_harness.h"
#if defined(__APPLE__)
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define CACHE_HAS_SANITIZER_ALLOCATOR 1
#endif
#endif
#if !defined(CACHE_HAS_SANITIZER_ALLOCATOR) && \
    (defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__))
#define CACHE_HAS_SANITIZER_ALLOCATOR 1
#endif
#if !defined(CACHE_HAS_SANITIZER_ALLOCATOR)
#include <malloc/malloc.h>
#endif
#endif

#include "cache/binlog.h"
#include "cache/cache_engine.h"
#include "cache/hash_slot.h"
#include "command/command_dispatcher.h"
#include "common/hash.h"
#include "repl/snapshot_codec.h"

CACHE_TEST(Fnva64MatchesKnownVector) {
  test::Require(common::Fnva64("hello") == 0xa430d84680aabd0bULL, "FNV-1a hash vector for hello");
}

CACHE_TEST(HashSlotPublishesWriteAndBinlogAtomically) {
  cache::HashSlot slot;
  const std::uint64_t now_us = 1000;

  cache::BinlogRecord record;
  record.args = {"SET", "key", "value"};

  cache::WriteResult result = slot.MutateKey(
      "key",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("value")};
      },
      [&]() { return std::move(record); }, now_us);
  test::Require(result.changed, "SET changes slot");
  test::Require(result.seq == 1, "first write seq is 1");

  auto read = slot.Get("key", now_us);
  test::Require(read.has_value(), "string key exists");
  const cache::PackedString* value = read.value().StringValue();
  test::Require(value != nullptr, "string value exists");
  test::RequireEqual(value->ToString(), "value", "string value");

  auto logs = slot.CopyLogsAfter(0, 10);
  test::Require(logs.size() == 1, "one log exists");
  test::Require(logs[0].seq == 1, "log seq matches published seq");
  test::Require(slot.CopyLogsAfter(0, 0).empty(), "zero log limit returns none");

  slot.AckLogsThrough(1);
  test::Require(slot.CopyLogsAfter(0, 10).empty(), "acked log is removed");
}

CACHE_TEST(HashSlotInstallsReplicaSnapshotAndAdvancesSeq) {
  cache::HashSlot slot;
  const std::uint64_t now_us = 1000;

  cache::BinlogRecord initial;
  initial.args = {"SET", "old", "value"};
  slot.MutateKey(
      "old",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("value")};
      },
      [&]() { return std::move(initial); }, now_us);

  cache::ObjectMap snapshot_map;
  snapshot_map = snapshot_map.Set(cache::PackedString("fresh"),
                                  cache::RedisObject::MakeString("snapshot-value"));

  slot.InstallReplicaSnapshot(std::move(snapshot_map), 42);

  test::Require(!slot.Get("old", now_us).has_value(), "old value is replaced by snapshot");
  auto fresh = slot.Get("fresh", now_us);
  test::Require(fresh.has_value(), "snapshot value exists");
  const cache::PackedString* value = fresh.value().StringValue();
  test::Require(value != nullptr, "snapshot string exists");
  test::RequireEqual(value->ToString(), "snapshot-value", "snapshot value");
  test::Require(slot.Snapshot().published_seq == 42, "snapshot publishes base sequence");
  test::Require(slot.CopyLogsAfter(0, 10).empty(),
                "installing replica snapshot clears local binlog");

  slot.MarkReplicaAppliedSeq(45);
  test::Require(slot.Snapshot().published_seq == 45, "replica applied seq advances published seq");
  slot.MarkReplicaAppliedSeq(44);
  test::Require(slot.Snapshot().published_seq == 45, "replica applied seq never moves backwards");
}

CACHE_TEST(CacheEngineInstallsReplicaSnapshotBySlot) {
  cache::CacheEngine engine;
  const std::size_t slot_id = common::SlotForKey("fresh");
  cache::ObjectMap snapshot_map;
  snapshot_map =
      snapshot_map.Set(cache::PackedString("fresh"), cache::RedisObject::MakeString("from-engine"));

  engine.InstallSlotReplicaSnapshot(slot_id, std::move(snapshot_map), 9);

  auto fresh = engine.Get("fresh", 1000);
  test::Require(fresh.has_value(), "engine snapshot value exists");
  test::RequireEqual(fresh.value().StringValue()->ToString(), "from-engine",
                     "engine snapshot value");
  test::Require(engine.SlotById(slot_id).Snapshot().published_seq == 9,
                "engine publishes snapshot seq");
}

CACHE_TEST(BinlogBufferTracksBytesAndTrimBoundaries) {
  cache::BinlogBuffer buffer;

  cache::BinlogRecord first;
  first.seq = 1;
  first.args = {"SET", "k", "v"};
  const std::size_t first_bytes = cache::EstimateBinlogRecordBytes(first);
  buffer.Append(first);

  cache::BinlogRecord second;
  second.seq = 2;
  second.args = {"APPEND", "k", "tail"};
  const std::size_t second_bytes = cache::EstimateBinlogRecordBytes(second);
  buffer.Append(second);

  test::Require(buffer.RetainedBytes() == first_bytes + second_bytes,
                "binlog retained bytes include both records");
  test::Require(buffer.MinSeq() == 1, "min seq tracks first record");
  test::Require(buffer.MaxSeq() == 2, "max seq tracks last record");

  const std::size_t removed = buffer.AckThroughAndCountBytes(1);
  test::Require(removed == first_bytes, "trim returns removed bytes");
  test::Require(buffer.RetainedBytes() == second_bytes, "trim subtracts retained bytes");

  buffer.Clear();
  test::Require(buffer.RetainedBytes() == 0, "clear resets retained bytes");
  test::Require(buffer.MinSeq() == 0, "clear resets min seq");
  test::Require(buffer.MaxSeq() == 0, "clear resets max seq");
}

CACHE_TEST(HashSlotExposesRetainedLogStats) {
  cache::HashSlot slot;
  cache::BinlogRecord record;
  record.args = {"SET", "k", "v"};

  slot.MutateKey(
      "k",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("v")};
      },
      [&]() { return std::move(record); }, 1000);

  test::Require(slot.RetainedLogBytes() > 0, "slot reports retained bytes");
  const auto [min_seq, max_seq] = slot.RetainedLogSeqRange();
  test::Require(min_seq == 1, "slot reports min retained seq");
  test::Require(max_seq == 1, "slot reports max retained seq");

  const std::size_t removed = slot.AckLogsThroughAndCountBytes(1);
  test::Require(removed > 0, "slot trim reports removed bytes");
  test::Require(slot.RetainedLogBytes() == 0, "slot retained bytes reset");
}

CACHE_TEST(HashSlotSetOverwritingExpiredKeyReportsCreated) {
  cache::HashSlot slot;
  cache::BinlogRecord r1;
  r1.args = {"SET", "k", "v1"};
  auto first = slot.MutateKey(
      "k",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("v1").WithDeadline(200)};
      },
      [&]() { return std::move(r1); }, 100);
  test::Require(first.created, "initial set reports created");

  cache::BinlogRecord r2;
  r2.args = {"SET", "k", "v2"};
  auto second = slot.MutateKey(
      "k",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("v2")};
      },
      [&]() { return std::move(r2); }, 300);
  test::Require(second.created, "overwriting expired key reports created");
}

CACHE_TEST(BinlogBufferReleasesBackingMemoryWhenEmptied) {
  constexpr std::size_t kBufferCount = 4096;
  std::vector<cache::BinlogBuffer> buffers(kBufferCount);

#if defined(__APPLE__) && !defined(CACHE_HAS_SANITIZER_ALLOCATOR)
  auto live_heap_bytes = []() -> std::size_t {
    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);
    return stats.size_in_use;
  };
  const std::size_t baseline = live_heap_bytes();
#endif

  for (auto& buffer : buffers) {
    cache::BinlogRecord record;
    record.seq = 1;
    record.args = {"SET", "k", "v"};
    buffer.Append(std::move(record));
  }

#if defined(__APPLE__) && !defined(CACHE_HAS_SANITIZER_ALLOCATOR)
  const std::size_t after_append = live_heap_bytes();
  test::Require(after_append >= baseline + 8 * 1024 * 1024,
                "deque blocks are allocated across touched buffers");
#endif

  for (auto& buffer : buffers) {
    const std::size_t removed = buffer.AckThroughAndCountBytes(1);
    test::Require(removed > 0, "ack removes retained record");
    test::Require(buffer.RetainedBytes() == 0, "ack resets retained bytes");
    test::Require(buffer.MinSeq() == 0 && buffer.MaxSeq() == 0, "ack resets seq bounds");
    test::Require(buffer.CopyAfter(0, 10).empty(), "ack empties records");
  }

#if defined(__APPLE__) && !defined(CACHE_HAS_SANITIZER_ALLOCATOR)
  const std::size_t after_ack = live_heap_bytes();
  test::Require(after_ack <= baseline + 1024 * 1024, "ack releases empty deque backing blocks");
#endif

  for (auto& buffer : buffers) {
    cache::BinlogRecord record;
    record.seq = 2;
    record.args = {"SET", "k", "v2"};
    buffer.Append(std::move(record));
  }
  test::Require(buffers[0].CopyAfter(0, 10).size() == 1 && buffers[0].CopyAfter(0, 10)[0].seq == 2,
                "append works after ack releases storage");

  for (auto& buffer : buffers) {
    buffer.Clear();
    test::Require(buffer.RetainedBytes() == 0, "clear resets retained bytes");
    test::Require(buffer.CopyAfter(0, 10).empty(), "clear empties records");
  }

#if defined(__APPLE__) && !defined(CACHE_HAS_SANITIZER_ALLOCATOR)
  const std::size_t after_clear = live_heap_bytes();
  test::Require(after_clear <= baseline + 1024 * 1024, "clear releases empty deque backing blocks");
#endif

  cache::BinlogRecord r3;
  r3.seq = 3;
  r3.args = {"SET", "k", "v3"};
  cache::BinlogRecord r4;
  r4.seq = 4;
  r4.args = {"SET", "k", "v4"};
  buffers[0].Append(std::move(r3));
  buffers[0].Append(std::move(r4));
  test::Require(buffers[0].AckThroughAndCountBytes(3) > 0, "partial ack removes first record");
  test::Require(buffers[0].MinSeq() == 4 && buffers[0].MaxSeq() == 4,
                "partial ack preserves remaining record");
  test::Require(buffers[0].AckThroughAndCountBytes(4) > 0 && buffers[0].RetainedBytes() == 0,
                "final ack empties buffer cleanly");
}

CACHE_TEST(LargeHashTrieHandlesConcurrentReadsWritesAndSnapshots) {
  cache::CacheEngine engine;
  engine.DisableBinlog();
  command::CommandDispatcher dispatcher;
  constexpr std::uint64_t now_us = 1'000'000;
  constexpr int kInitialFields = 1000;

  // Prefill past compact promotion threshold into Hash-Trie.
  for (int i = 0; i < kInitialFields; ++i) {
    const std::string field = "f:" + std::to_string(i);
    const std::string val = "init_" + std::to_string(i) + "_padding_value";
    auto r = dispatcher.Execute(std::vector<std::string>{"HSET", "big_hash", field, val}, engine,
                                now_us);
    test::Require(r.type == protocol::ResponseType::kInteger && r.integer == 1,
                  "prefill field inserted");
  }
  const std::size_t slot_id = common::SlotForKey("big_hash");

  std::atomic<bool> done{false};
  std::atomic<bool> failed{false};

  std::thread writer([&]() {
    for (int iter = 0; iter < 500; ++iter) {
      const std::string field = "f:" + std::to_string(iter % kInitialFields);
      const std::string val = "v:" + std::to_string(iter) + ":0123456789abcdef";
      auto r = dispatcher.Execute(std::vector<std::string>{"HSET", "big_hash", field, val}, engine,
                                  now_us);
      if (r.type != protocol::ResponseType::kInteger) failed.store(true);
    }
    done.store(true);
  });

  std::thread reader([&]() {
    int i = 0;
    while (!done.load()) {
      const std::string field = "f:" + std::to_string((i++) % kInitialFields);
      auto r =
          dispatcher.Execute(std::vector<std::string>{"HGET", "big_hash", field}, engine, now_us);
      if (r.type != protocol::ResponseType::kBulkString || r.text.empty()) {
        failed.store(true);
      }
    }
  });

  std::thread snapshotter([&]() {
    int snaps = 0;
    while (!done.load() || snaps < 3) {
      const auto snap = engine.SlotById(slot_id).Snapshot();
      const std::string payload = repl::EncodeSnapshotPayload(snap.map);
      const auto decoded = repl::DecodeSnapshotPayload(payload);
      if (!decoded) {
        failed.store(true);
        break;
      }
      const auto* obj = decoded->FindAs(std::string_view("big_hash"));
      if (obj == nullptr || obj->Hash() == nullptr ||
          obj->Hash()->Size() != static_cast<std::size_t>(kInitialFields)) {
        failed.store(true);
        break;
      }
      ++snaps;
    }
  });

  writer.join();
  reader.join();
  snapshotter.join();
  test::Require(!failed.load(),
                "concurrent reads, writes, and V1 snapshots stay consistent on Hash-Trie");
}

CACHE_TEST(HashSlotVisitStringAndSetPlainStringPreserveSemantics) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  constexpr std::uint64_t t0 = 1'000'000;

  // Missing key -> kNotFound
  bool called = false;
  auto st = engine.VisitString("missing", t0, [&](std::string_view) { called = true; });
  test::Require(st == cache::StringLookupStatus::kNotFound && !called,
                "VisitString reports kNotFound on missing key");

  // Small (<= 4096 B) and large (> 4096 B) strings
  const std::string small_val = "hello-world-16bb";
  const std::string large_val(8192, 'L');
  engine.SetPlainString("k_small", small_val, t0);
  engine.SetPlainString("k_large", large_val, t0);

  std::string got;
  st = engine.VisitString("k_small", t0, [&](std::string_view v) { got.assign(v); });
  test::Require(st == cache::StringLookupStatus::kFound && got == small_val,
                "VisitString reads inline small string");

  got.clear();
  st = engine.VisitString("k_large", t0, [&](std::string_view v) { got.assign(v); });
  test::Require(st == cache::StringLookupStatus::kFound && got == large_val,
                "VisitString reads large string outside value_mutex_");

  // Expired key -> kNotFound; SetPlainString clears TTL
  test::Require(engine.Expire("k_small", 1, t0), "expire sets TTL");
  st = engine.VisitString("k_small", t0 + 2'000'000, [&](std::string_view) { called = true; });
  test::Require(st == cache::StringLookupStatus::kNotFound && !called,
                "VisitString treats expired string as kNotFound");
  engine.SetPlainString("k_small", "fresh", t0);
  test::Require(engine.Ttl("k_small", t0) == -1, "SetPlainString clears existing TTL");

  // Non-string key -> kWrongType; SetPlainString overwrites non-string
  dispatcher.Execute(std::vector<std::string>{"HSET", "hkey", "f", "v"}, engine, t0);
  st = engine.VisitString("hkey", t0, [&](std::string_view) { called = true; });
  test::Require(st == cache::StringLookupStatus::kWrongType && !called,
                "VisitString reports kWrongType on hash");
  engine.SetPlainString("hkey", "now-string", t0);
  got.clear();
  st = engine.VisitString("hkey", t0, [&](std::string_view v) { got.assign(v); });
  test::Require(st == cache::StringLookupStatus::kFound && got == "now-string",
                "SetPlainString overwrites non-string object");
}
