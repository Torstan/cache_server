#include <array>
#include <atomic>
#include <limits>
#include <span>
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
#include "cache/slot_root.h"
#include "command/command_dispatcher.h"
#include "common/hash.h"
#include "repl/snapshot_codec.h"
#include "resp_test_utils.h"

CACHE_TEST(Fnva64MatchesKnownVector) {
  test::Require(common::Fnva64("hello") == 0xa430d84680aabd0bULL, "FNV-1a hash vector for hello");
}

CACHE_TEST(HashSlotPublishesWriteAndBinlogAtomically) {
  cache::CacheEngine engine;
  const std::size_t slot_id = common::SlotForKey("key");
  const std::uint64_t now_us = 1000;

  const bool changed = engine.MutateKey(
      "key",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("value")};
      },
      [](auto&& emit) {
        const std::array<std::string_view, 3> views = {"SET", "key", "value"};
        emit(views);
      },
      now_us);
  test::Require(changed, "SET changes slot");
  test::Require(engine.SlotPublishedSeq(slot_id) == 1, "first write seq is 1");

  auto read = test::GetObject(engine, "key", now_us);
  test::Require(read.has_value(), "string key exists");
  const cache::PackedString* value = read.value().StringValue();
  test::Require(value != nullptr, "string value exists");
  test::RequireEqual(value->ToString(), "value", "string value");

  auto logs = engine.CopySlotLogsAfter(slot_id, 0, 10);
  test::Require(logs.size() == 1, "one log exists");
  test::Require(logs[0].seq == 1, "log seq matches published seq");
  test::Require(engine.CopySlotLogsAfter(slot_id, 0, 0).empty(), "zero log limit returns none");

  engine.AckSlotLogsThrough(slot_id, 1);
  test::Require(engine.CopySlotLogsAfter(slot_id, 0, 10).empty(), "acked log is removed");
}

CACHE_TEST(HashSlotInstallsReplicaSnapshotAndAdvancesSeq) {
  cache::CacheEngine engine;
  const std::size_t slot_id = common::SlotForKey("old");
  const std::uint64_t now_us = 1000;

  engine.MutateKey(
      "old",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("value")};
      },
      [](auto&& emit) {
        const std::array<std::string_view, 3> views = {"SET", "old", "value"};
        emit(views);
      },
      now_us);

  cache::ObjectMap snapshot_map;
  snapshot_map = snapshot_map.Set(cache::PackedString("fresh"),
                                  cache::RedisObject::MakeString("snapshot-value"));

  engine.InstallSlotReplicaSnapshot(slot_id, std::move(snapshot_map), 42);

  test::Require(!test::GetObject(engine, "old", now_us).has_value(),
                "old value is replaced by snapshot");
  const auto snap = engine.SnapshotSlot(slot_id);
  const cache::RedisObject* fresh = snap.map.FindAs(std::string_view("fresh"));
  test::Require(fresh != nullptr && !fresh->IsExpired(now_us), "snapshot value exists");
  const cache::PackedString* value = fresh->StringValue();
  test::Require(value != nullptr, "snapshot string exists");
  test::RequireEqual(value->ToString(), "snapshot-value", "snapshot value");
  test::Require(snap.published_seq == 42, "snapshot publishes base sequence");
  test::Require(engine.CopySlotLogsAfter(slot_id, 0, 10).empty(),
                "installing replica snapshot clears local binlog");

  engine.MarkSlotReplicaAppliedSeq(slot_id, 45);
  test::Require(engine.SnapshotSlot(slot_id).published_seq == 45,
                "replica applied seq advances published seq");
  engine.MarkSlotReplicaAppliedSeq(slot_id, 44);
  test::Require(engine.SnapshotSlot(slot_id).published_seq == 45,
                "replica applied seq never moves backwards");
}

CACHE_TEST(CacheEngineInstallsReplicaSnapshotBySlot) {
  cache::CacheEngine engine;
  const std::size_t slot_id = common::SlotForKey("fresh");
  cache::ObjectMap snapshot_map;
  snapshot_map =
      snapshot_map.Set(cache::PackedString("fresh"), cache::RedisObject::MakeString("from-engine"));

  engine.InstallSlotReplicaSnapshot(slot_id, std::move(snapshot_map), 9);

  auto fresh = test::GetObject(engine, "fresh", 1000);
  test::Require(fresh.has_value() && fresh->StringValue() != nullptr,
                "engine snapshot value exists");
  test::RequireEqual(fresh->StringValue()->ToString(), "from-engine", "engine snapshot value");
  test::Require(engine.SnapshotSlot(slot_id).published_seq == 9, "engine publishes snapshot seq");
}

CACHE_TEST(BinlogBufferTracksBytesAndTrimBoundaries) {
  cache::BinlogBuffer buffer;

  cache::BinlogRecord first;
  first.seq = 1;
  first.args = {"SET", "k", "v"};
  const std::size_t first_bytes = cache::EstimateBinlogRecordBytes(first);
  const std::array<std::string_view, 3> first_views = {"SET", "k", "v"};
  buffer.AppendViews(cache::BinlogRecordMeta{.seq = 1}, first_views);

  cache::BinlogRecord second;
  second.seq = 2;
  second.args = {"APPEND", "k", "tail"};
  const std::size_t second_bytes = cache::EstimateBinlogRecordBytes(second);
  const std::array<std::string_view, 3> second_views = {"APPEND", "k", "tail"};
  buffer.AppendViews(cache::BinlogRecordMeta{.seq = 2}, second_views);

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
  cache::CacheEngine engine;
  const std::size_t slot_id = common::SlotForKey("k");

  engine.MutateKey(
      "k",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("v")};
      },
      [](auto&& emit) {
        const std::array<std::string_view, 3> views = {"SET", "k", "v"};
        emit(views);
      },
      1000);

  test::Require(engine.SlotRetainedLogBytes(slot_id) > 0, "slot reports retained bytes");
  const auto [min_seq, max_seq] = engine.SlotRetainedLogSeqRange(slot_id);
  test::Require(min_seq == 1, "slot reports min retained seq");
  test::Require(max_seq == 1, "slot reports max retained seq");

  const std::size_t removed = engine.AckSlotLogsThroughAndCountBytes(slot_id, 1);
  test::Require(removed > 0, "slot trim reports removed bytes");
  test::Require(engine.SlotRetainedLogBytes(slot_id) == 0, "slot retained bytes reset");
}

CACHE_TEST(ReadSlotBacklogReportsConsistentResumeView) {
  constexpr std::size_t kNoByteLimit = std::numeric_limits<std::size_t>::max();
  cache::CacheEngine engine;
  const std::size_t slot_id = common::SlotForKey("k");
  auto seqs = [](const cache::SlotBacklog& backlog) {
    std::vector<std::uint64_t> out;
    out.reserve(backlog.records.size());
    for (const auto& record : backlog.records) out.push_back(record.seq);
    return out;
  };

  auto empty = engine.ReadSlotBacklog(slot_id, 0, 10, kNoByteLimit);
  test::Require(empty.published_seq == 0 && !empty.need_snapshot && empty.records.empty(),
                "fresh slot is caught up at seq 0");

  for (int i = 0; i < 3; ++i) engine.SetPlainString("k", "v" + std::to_string(i), 1000);

  auto full = engine.ReadSlotBacklog(slot_id, 0, 10, kNoByteLimit);
  test::Require(full.published_seq == 3 && !full.need_snapshot, "retained logs cover seq 1");
  test::Require(seqs(full) == std::vector<std::uint64_t>{1, 2, 3}, "all retained logs returned");
  test::RequireEqual(full.records[2].args[2], "v2", "record payload preserved");

  auto limited = engine.ReadSlotBacklog(slot_id, 0, 2, kNoByteLimit);
  test::Require(seqs(limited) == std::vector<std::uint64_t>{1, 2}, "record limit honored");
  auto one_oversized = engine.ReadSlotBacklog(slot_id, 0, 10, 0);
  test::Require(seqs(one_oversized) == std::vector<std::uint64_t>{1},
                "zero byte budget still yields one record");
  auto probe = engine.ReadSlotBacklog(slot_id, 0, 0, 0);
  test::Require(probe.published_seq == 3 && !probe.need_snapshot && probe.records.empty(),
                "zero limit only probes resumability");

  auto caught_up = engine.ReadSlotBacklog(slot_id, 3, 10, kNoByteLimit);
  test::Require(!caught_up.need_snapshot && caught_up.records.empty(), "caught-up replica");
  auto ahead = engine.ReadSlotBacklog(slot_id, 5, 10, kNoByteLimit);
  test::Require(ahead.published_seq == 3 && ahead.need_snapshot && ahead.records.empty(),
                "replica ahead of primary needs snapshot");

  engine.AckSlotLogsThrough(slot_id, 2);
  auto trimmed = engine.ReadSlotBacklog(slot_id, 1, 10, kNoByteLimit);
  test::Require(trimmed.need_snapshot && trimmed.records.empty(),
                "resume point below retained range needs snapshot");
  auto resumed = engine.ReadSlotBacklog(slot_id, 2, 10, kNoByteLimit);
  test::Require(!resumed.need_snapshot && seqs(resumed) == std::vector<std::uint64_t>{3},
                "resume point at retained head streams remaining logs");

  engine.AckSlotLogsThrough(slot_id, 3);
  auto drained = engine.ReadSlotBacklog(slot_id, 2, 10, kNoByteLimit);
  test::Require(drained.need_snapshot && drained.records.empty(),
                "empty buffer behind published seq needs snapshot");
  auto drained_caught_up = engine.ReadSlotBacklog(slot_id, 3, 10, kNoByteLimit);
  test::Require(!drained_caught_up.need_snapshot, "empty buffer at published seq is caught up");

  engine.SetBinlogEnabled(false);
  engine.SetPlainString("k", "unlogged", 1000);
  auto unlogged = engine.ReadSlotBacklog(slot_id, 3, 10, kNoByteLimit);
  test::Require(unlogged.published_seq == 4 && unlogged.need_snapshot && unlogged.records.empty(),
                "write with binlog disabled forces snapshot");
}

CACHE_TEST(HashSlotSetOverwritingExpiredKeyTreatsExpiredAsMissing) {
  cache::CacheEngine engine;
  const std::size_t slot_id = common::SlotForKey("k");
  const bool first = engine.MutateKey(
      "k",
      [](const cache::RedisObject* existing) {
        test::Require(existing == nullptr, "initial set sees no existing object");
        return cache::MutationResult{true, cache::RedisObject::MakeString("v1").WithDeadline(200)};
      },
      [](auto&& emit) {
        const std::array<std::string_view, 3> views = {"SET", "k", "v1"};
        emit(views);
      },
      100);
  test::Require(first && engine.SlotPublishedSeq(slot_id) == 1, "initial set commits");

  const bool second = engine.MutateKey(
      "k",
      [](const cache::RedisObject* existing) {
        test::Require(existing == nullptr, "overwriting expired key sees no live object");
        return cache::MutationResult{true, cache::RedisObject::MakeString("v2")};
      },
      [](auto&& emit) {
        const std::array<std::string_view, 3> views = {"SET", "k", "v2"};
        emit(views);
      },
      300);
  test::Require(second && engine.SlotPublishedSeq(slot_id) == 2, "overwriting expired key commits");
  const auto updated = test::GetObject(engine, "k", 300);
  test::Require(updated.has_value() && updated->DeadlineUs() == 0 &&
                    updated->StringValue() != nullptr && updated->StringValue()->View() == "v2",
                "overwritten key has new value without stale deadline");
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

  const std::string payload(2048, 'x');
  const std::array<std::string_view, 3> r1_views = {"SET", "k", payload};
  for (auto& buffer : buffers) {
    buffer.AppendViews(cache::BinlogRecordMeta{.seq = 1}, r1_views);
  }

#if defined(__APPLE__) && !defined(CACHE_HAS_SANITIZER_ALLOCATOR)
  const std::size_t after_append = live_heap_bytes();
  test::Require(after_append >= baseline + std::size_t{6} * 1024 * 1024,
                "flat binlog arenas are allocated across touched buffers");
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
  test::Require(after_ack <= baseline + std::size_t{1024} * 1024,
                "ack releases empty deque backing blocks");
#endif

  const std::array<std::string_view, 3> r2_views = {"SET", "k", "v2"};
  for (auto& buffer : buffers) {
    buffer.AppendViews(cache::BinlogRecordMeta{.seq = 2}, r2_views);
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
  test::Require(after_clear <= baseline + std::size_t{1024} * 1024,
                "clear releases empty deque backing blocks");
#endif

  const std::array<std::string_view, 3> r3_views = {"SET", "k", "v3"};
  const std::array<std::string_view, 3> r4_views = {"SET", "k", "v4"};
  buffers[0].AppendViews(cache::BinlogRecordMeta{.seq = 3}, r3_views);
  buffers[0].AppendViews(cache::BinlogRecordMeta{.seq = 4}, r4_views);
  test::Require(buffers[0].AckThroughAndCountBytes(3) > 0, "partial ack removes first record");
  test::Require(buffers[0].MinSeq() == 4 && buffers[0].MaxSeq() == 4,
                "partial ack preserves remaining record");
  test::Require(buffers[0].AckThroughAndCountBytes(4) > 0 && buffers[0].RetainedBytes() == 0,
                "final ack empties buffer cleanly");
}

CACHE_TEST(BinlogBufferAppendViewsCompactsAndPreservesRecords) {
  cache::BinlogBuffer buffer;
  constexpr std::size_t kTotal = 4096;
  std::size_t expected_bytes = 0;
  for (std::size_t i = 1; i <= kTotal; ++i) {
    const std::string val = "val-" + std::to_string(i);
    const std::array<std::string_view, 3> views = {"SET", "hotkey", val};
    buffer.AppendViews(cache::BinlogRecordMeta{i, 1000 + i, i % 2 == 0 ? 5000 + i : 0}, views);
    cache::BinlogRecord sample;
    sample.args = {"SET", "hotkey", val};
    expected_bytes += cache::EstimateBinlogRecordBytes(sample);
  }
  test::Require(buffer.MinSeq() == 1 && buffer.MaxSeq() == kTotal, "seq range matches batch");
  test::Require(buffer.RetainedBytes() == expected_bytes, "retained bytes match batch estimate");

  // Partial ack past halfway triggers CompactIfNeeded() and shifts remaining offsets cleanly.
  const std::size_t ack_seq = 2500;
  const std::size_t removed = buffer.AckThroughAndCountBytes(ack_seq);
  test::Require(removed > 0 && buffer.RetainedBytes() == expected_bytes - removed,
                "partial ack subtracts exact removed bytes");
  test::Require(buffer.MinSeq() == ack_seq + 1 && buffer.MaxSeq() == kTotal,
                "post-compaction seq bounds preserved");

  const auto remaining = buffer.CopyAfter(ack_seq, kTotal);
  test::Require(remaining.size() == kTotal - ack_seq, "all unacked records survive compaction");
  for (std::size_t idx = 0; idx < remaining.size(); ++idx) {
    const std::uint64_t seq = ack_seq + 1 + idx;
    test::Require(remaining[idx].seq == seq && remaining[idx].written_at_us == 1000 + seq &&
                      remaining[idx].deadline_us == (seq % 2 == 0 ? 5000 + seq : 0),
                  "record metadata survives compaction");
    test::Require(remaining[idx].args.size() == 3 && remaining[idx].args[0] == "SET" &&
                      remaining[idx].args[1] == "hotkey" &&
                      remaining[idx].args[2] == "val-" + std::to_string(seq),
                  "record payload views survive compaction");
  }

  test::Require(buffer.AckThroughAndCountBytes(kTotal) == expected_bytes - removed,
                "final ack drains all remaining bytes");
  test::Require(buffer.Empty() && buffer.RetainedBytes() == 0, "final ack empties buffer");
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
    auto r = test::Exec(dispatcher, engine, now_us, {"HSET", "big_hash", field, val});
    test::Require(r.type == test::ResponseType::kInteger && r.integer == 1,
                  "prefill field inserted");
  }
  const std::size_t slot_id = common::SlotForKey("big_hash");

  std::atomic<bool> done{false};
  std::atomic<bool> failed{false};

  std::thread writer([&]() {
    for (int iter = 0; iter < 500; ++iter) {
      const std::string field = "f:" + std::to_string(iter % kInitialFields);
      const std::string val = "v:" + std::to_string(iter) + ":0123456789abcdef";
      auto r = test::Exec(dispatcher, engine, now_us, {"HSET", "big_hash", field, val});
      if (r.type != test::ResponseType::kInteger) failed.store(true);
    }
    done.store(true);
  });

  std::thread reader([&]() {
    int i = 0;
    while (!done.load()) {
      const std::string field = "f:" + std::to_string((i++) % kInitialFields);
      auto r = test::Exec(dispatcher, engine, now_us, {"HGET", "big_hash", field});
      if (r.type != test::ResponseType::kBulkString || r.text.empty()) {
        failed.store(true);
      }
    }
  });

  std::thread snapshotter([&]() {
    int snaps = 0;
    while (!done.load() || snaps < 3) {
      const auto snap = engine.SnapshotSlot(slot_id);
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

CACHE_TEST(SetPlainStringAndSingleKeyBatchVisitPreserveSemantics) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  constexpr std::uint64_t t0 = 1'000'000;

  auto visit_one = [&](std::string_view key, std::uint64_t now_us, std::string* out) {
    cache::StringLookupStatus status = cache::StringLookupStatus::kNotFound;
    engine.GetBatchVisit(std::span<const std::string_view>(&key, 1), now_us,
                         [&](std::size_t, cache::StringLookupStatus st, std::string_view v) {
                           status = st;
                           if (st == cache::StringLookupStatus::kFound) out->assign(v);
                         });
    return status;
  };

  // Missing key -> kNotFound
  std::string got;
  test::Require(
      visit_one("missing", t0, &got) == cache::StringLookupStatus::kNotFound && got.empty(),
      "GetBatchVisit reports kNotFound on missing key");

  // Small and large strings
  const std::string small_val = "hello-world-16bb";
  const std::string large_val(8192, 'L');
  engine.SetPlainString("k_small", small_val, t0);
  engine.SetPlainString("k_large", large_val, t0);

  test::Require(
      visit_one("k_small", t0, &got) == cache::StringLookupStatus::kFound && got == small_val,
      "GetBatchVisit reads small string");
  got.clear();
  test::Require(
      visit_one("k_large", t0, &got) == cache::StringLookupStatus::kFound && got == large_val,
      "GetBatchVisit reads large string");

  // Expired key -> kNotFound; SetPlainString clears TTL
  test::Require(engine.Expire("k_small", 1, t0), "expire sets TTL");
  got.clear();
  test::Require(
      visit_one("k_small", t0 + 2'000'000, &got) == cache::StringLookupStatus::kNotFound &&
          got.empty(),
      "GetBatchVisit treats expired string as kNotFound");
  engine.SetPlainString("k_small", "fresh", t0);
  const auto refreshed = test::GetObject(engine, "k_small", t0);
  test::Require(refreshed.has_value() && refreshed->DeadlineUs() == 0,
                "SetPlainString clears existing TTL");

  // Non-string key -> kWrongType; SetPlainString overwrites non-string
  (void)test::Exec(dispatcher, engine, t0, {"HSET", "hkey", "f", "v"});
  got.clear();
  test::Require(visit_one("hkey", t0, &got) == cache::StringLookupStatus::kWrongType && got.empty(),
                "GetBatchVisit reports kWrongType on hash");
  engine.SetPlainString("hkey", "now-string", t0);
  test::Require(
      visit_one("hkey", t0, &got) == cache::StringLookupStatus::kFound && got == "now-string",
      "SetPlainString overwrites non-string object");
}

CACHE_TEST(EbrDomainReclaimsRetiredItemsAcrossThreadsAndLifecycle) {
  std::atomic<int> destroyed{0};
  auto deleter = [](void* ptr) {
    auto* counter = static_cast<std::atomic<int>*>(ptr);
    counter->fetch_add(1, std::memory_order_relaxed);
  };

  {
    cache::EbrDomain domain;
    std::atomic<bool> reader_entered{false};
    std::atomic<bool> release_reader{false};

    std::thread reader([&]() {
      cache::EbrGuard outer(domain);
      cache::EbrGuard inner(domain);  // Verify reentrant guard does not exit early.
      reader_entered.store(true, std::memory_order_release);
      while (!release_reader.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });

    while (!reader_entered.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }

    for (int i = 0; i < 10; ++i) {
      domain.Retire(&destroyed, deleter);
    }
    domain.TryReclaim();
    test::Require(destroyed.load(std::memory_order_relaxed) == 0,
                  "active EBR reader delays reclamation of retired items");

    release_reader.store(true, std::memory_order_release);
    reader.join();

    domain.TryReclaim();
    test::Require(destroyed.load(std::memory_order_relaxed) == 10,
                  "retired items are reclaimed once reader exits");

    // Spawn and exit short-lived threads that retire items to verify thread-exit flush & reuse.
    for (int t = 0; t < 16; ++t) {
      std::thread worker([&]() {
        cache::EbrGuard guard(domain);
        domain.Retire(&destroyed, deleter);
      });
      worker.join();
    }

    // Long-lived writer thread drains its own retired items when idle via TryReclaim().
    std::atomic<bool> writer_retired{false};
    std::atomic<bool> trigger_reclaim{false};
    std::atomic<bool> writer_reclaimed{false};
    std::atomic<bool> stop_writer{false};
    std::thread idle_writer([&]() {
      for (int i = 0; i < 8; ++i) {
        domain.Retire(&destroyed, deleter);
      }
      writer_retired.store(true, std::memory_order_release);
      while (!trigger_reclaim.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      domain.TryReclaim();
      writer_reclaimed.store(true, std::memory_order_release);
      while (!stop_writer.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });
    while (!writer_retired.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    domain.TryReclaim();
    test::Require(destroyed.load(std::memory_order_relaxed) == 34,
                  "background TryReclaim drains orphans and live idle writer rings");
    trigger_reclaim.store(true, std::memory_order_release);
    while (!writer_reclaimed.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    test::Require(destroyed.load(std::memory_order_relaxed) == 34,
                  "owning thread TryReclaim is an idempotent no-op once background drained ring");
    stop_writer.store(true, std::memory_order_release);
    idle_writer.join();

    // Leave one pending item to verify ~EbrDomain() drains non-empty queues.
    domain.Retire(&destroyed, deleter);
  }
  // Destructor must drain every remaining retired item cleanly.
  test::Require(destroyed.load(std::memory_order_relaxed) == 35,
                "EbrDomain destructor drains all pending and retired items");
}

CACHE_TEST(CacheEngineGetBatchVisitHandlesMixedStatusesAndLargeBatches) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  constexpr std::uint64_t t0 = 1'000'000;

  // Empty batch is a no-op.
  test::Require(engine.CountLiveKeys(std::span<const std::string_view>{}, t0) == 0,
                "empty CountLiveKeys returns 0");
  bool empty_called = false;
  engine.GetBatchVisit(
      std::span<const std::string_view>{}, t0,
      [&](std::size_t, cache::StringLookupStatus, std::string_view) { empty_called = true; });
  test::Require(!empty_called, "empty GetBatchVisit invokes no callbacks");

  // Populate > 32 keys spanning multiple chunks, including expired, hash, and large values.
  constexpr std::size_t kLiveStrings = 70;
  std::vector<std::string> key_storage;
  key_storage.reserve(kLiveStrings + 4);
  for (std::size_t i = 0; i < kLiveStrings; ++i) {
    const std::string k = "batch:k:" + std::to_string(i);
    const std::string v = (i == 17) ? std::string(6000, 'X') : ("val:" + std::to_string(i));
    engine.SetPlainString(k, v, t0);
    key_storage.push_back(k);
  }
  engine.SetPlainString("batch:expired", "old", t0);
  test::Require(engine.Expire("batch:expired", 1, t0), "expire batch key");
  (void)test::Exec(dispatcher, engine, t0, {"HSET", "batch:hash", "f", "v"});

  key_storage.emplace_back("batch:missing");
  key_storage.emplace_back("batch:expired");
  key_storage.emplace_back("batch:hash");
  key_storage.emplace_back("batch:k:0");

  std::vector<std::string_view> views;
  views.reserve(key_storage.size());
  for (const auto& k : key_storage) views.emplace_back(k);

  // Single-key fast path (count == 1).
  std::size_t single_calls = 0;
  engine.GetBatchVisit(std::span<const std::string_view>(views).first(1), t0 + 2'000'000,
                       [&](std::size_t idx, cache::StringLookupStatus st, std::string_view val) {
                         ++single_calls;
                         test::Require(
                             idx == 0 && st == cache::StringLookupStatus::kFound && val == "val:0",
                             "single-key GetBatchVisit matches exact value");
                       });
  test::Require(single_calls == 1, "single-key GetBatchVisit invokes callback once");

  // Full multi-chunk batch (> 32 keys).
  std::size_t seen = 0;
  engine.GetBatchVisit(views, t0 + 2'000'000,
                       [&](std::size_t idx, cache::StringLookupStatus st, std::string_view val) {
                         test::Require(idx == seen, "GetBatchVisit preserves strict request order");
                         ++seen;
                         if (idx < kLiveStrings) {
                           const std::string expected = (idx == 17)
                                                            ? std::string(6000, 'X')
                                                            : ("val:" + std::to_string(idx));
                           test::Require(st == cache::StringLookupStatus::kFound && val == expected,
                                         "live string matches expected value in GetBatchVisit");
                         } else if (idx == kLiveStrings || idx == kLiveStrings + 1) {
                           test::Require(st == cache::StringLookupStatus::kNotFound && val.empty(),
                                         "missing and expired keys return kNotFound");
                         } else if (idx == kLiveStrings + 2) {
                           test::Require(st == cache::StringLookupStatus::kWrongType && val.empty(),
                                         "hash key returns kWrongType");
                         } else {
                           test::Require(st == cache::StringLookupStatus::kFound && val == "val:0",
                                         "trailing duplicate key returns expected value");
                         }
                       });
  test::Require(seen == views.size(), "GetBatchVisit visits every key in batch");
}

CACHE_TEST(CacheEngineConcurrentLockFreeReadsWritesAndSnapshots) {
  cache::CacheEngine engine;
  engine.DisableBinlog();
  constexpr std::uint64_t t0 = 1'000'000;
  constexpr int kHotKeys = 16;
  std::vector<std::string> keys;
  keys.reserve(kHotKeys);
  for (int i = 0; i < kHotKeys; ++i) {
    keys.push_back("ebr:hot:" + std::to_string(i));
    engine.SetPlainString(keys.back(), "init:" + std::to_string(i), t0);
  }
  std::vector<std::string_view> key_views(keys.begin(), keys.end());

  std::atomic<bool> done{false};
  std::atomic<bool> failed{false};

  std::thread writer1([&]() {
    for (int iter = 0; iter < 4000; ++iter) {
      const std::string& k = keys[static_cast<std::size_t>(iter % kHotKeys)];
      engine.SetPlainString(k, "w1:" + std::to_string(iter) + ":0123456789abcdef", t0);
    }
    done.store(true, std::memory_order_release);
  });

  std::thread writer2([&]() {
    for (int iter = 0; iter < 4000; ++iter) {
      const std::string& k = keys[static_cast<std::size_t>((iter * 7) % kHotKeys)];
      engine.SetPlainString(k, "w2:" + std::to_string(iter) + ":fedcba9876543210", t0);
    }
  });

  std::thread batch_reader([&]() {
    while (!done.load(std::memory_order_acquire)) {
      engine.GetBatchVisit(key_views, t0,
                           [&](std::size_t, cache::StringLookupStatus st, std::string_view val) {
                             if (st != cache::StringLookupStatus::kFound || val.empty()) {
                               failed.store(true, std::memory_order_relaxed);
                             }
                           });
    }
  });

  std::thread snapshot_reader([&]() {
    const std::size_t slot0 = common::SlotForKey(keys[0]);
    std::uint64_t last_seq = 0;
    while (!done.load(std::memory_order_acquire)) {
      const auto snap = engine.SnapshotSlot(slot0);
      if (snap.published_seq < last_seq) {
        failed.store(true, std::memory_order_relaxed);
      }
      last_seq = snap.published_seq;
      const auto* obj = snap.map.FindAs(std::string_view(keys[0]));
      if (obj == nullptr || obj->StringValue() == nullptr || obj->StringValue()->Empty()) {
        failed.store(true, std::memory_order_relaxed);
      }
    }
  });

  writer1.join();
  writer2.join();
  batch_reader.join();
  snapshot_reader.join();
  engine.TryReclaim();

  test::Require(!failed.load(std::memory_order_relaxed),
                "concurrent lock-free reads, batch visits, writes, and snapshots stay consistent");
}

CACHE_TEST(CompactSlotRootHandlesLifecyclePromotionAndSeqPreservation) {
  constexpr std::uint64_t t0 = 1'000'000;
  auto require_root_string = [&](const cache::SlotRoot* root, std::string_view key,
                                 std::uint64_t now_us, std::string_view expected,
                                 std::string_view msg) {
    std::string got;
    const auto st =
        cache::SlotRoot::VisitString(root, key, cache::SlotRoot::FingerprintForKey(key), now_us,
                                     [&](std::string_view val) { got.assign(val); });
    test::Require(st == cache::StringLookupStatus::kFound && got == expected, msg);
  };

  // 1. Direct SlotRoot storage-layout invariants (no EbrDomain / Bind plumbing).
  cache::UniqueSlotRoot root = cache::SlotRoot::UpsertPlainString(
      nullptr, 1, "k1", "value-larger-than-14-bytes", 0, cache::SlotRoot::FingerprintForKey("k1"));
  test::Require(root != nullptr && root->published_seq == 1,
                "first compact string write advances seq");
  require_root_string(root.get(), "k1", t0, "value-larger-than-14-bytes",
                      "first compact string write stores value");
  test::Require(root->IsCompact(), "single-key string slot uses CompactSlotRoot");
  test::Require(!root->HasDeadlines(), "no deadlines keeps compact header tight");

  // Expire sets deadline inline on compact root.
  auto exp_out = cache::SlotRoot::TransformKey(
      root.get(), 2, "k1", t0, [&](const cache::RedisObject* live) -> cache::MutationResult {
        test::Require(live != nullptr, "live object passed to expire transform");
        return {true, live->WithDeadline(t0 + 2'000'000)};
      });
  test::Require(exp_out.changed && exp_out.next_root != nullptr, "expire updates compact root");
  root = std::move(exp_out.next_root);
  test::Require(root->IsCompact() && root->HasDeadlines(), "compact slot tracks deadlines inline");
  test::Require(cache::SlotRoot::MinDeadline(root.get()) == t0 + 2'000'000,
                "compact slot reports min deadline");

  // Delete last key preserves published_seq via empty CompactSlotRoot.
  root = cache::SlotRoot::EraseLive(root.get(), 3, "k1", t0);
  test::Require(root != nullptr && root->published_seq == 3,
                "published_seq preserved after deleting last key");
  test::Require(root->IsCompact(), "empty slot with seq > 0 remains compact");
  test::Require(
      !cache::SlotRoot::IsLive(root.get(), "k1", cache::SlotRoot::FingerprintForKey("k1"), t0),
      "deleted key is gone");

  // Oversized string (> 4096 B) promotes cleanly to TreeSlotRoot without losing prior keys.
  root = cache::SlotRoot::UpsertPlainString(root.get(), 4, "small", "tiny", 0,
                                            cache::SlotRoot::FingerprintForKey("small"));
  const std::string huge(5000, 'H');
  root = cache::SlotRoot::UpsertPlainString(root.get(), 5, "huge", huge, 0,
                                            cache::SlotRoot::FingerprintForKey("huge"));
  test::Require(root != nullptr && !root->IsCompact(), "oversized value promotes to TreeSlotRoot");
  require_root_string(root.get(), "small", t0, "tiny", "existing key preserved on promotion");
  require_root_string(root.get(), "huge", t0, huge, "oversized value readable after promotion");

  // Replica snapshot of pure strings installs directly as CompactSlotRoot.
  cache::ObjectMap snap_map;
  snap_map = snap_map.Set(cache::PackedString("r1"), cache::RedisObject::MakeString("rv1"));
  snap_map = snap_map.Set(cache::PackedString("r2"),
                          cache::RedisObject::MakeString("rv2").WithDeadline(t0 + 5'000'000));
  root = cache::SlotRoot::FromObjectMap(snap_map, 99);
  test::Require(root != nullptr && root->IsCompact() && root->HasDeadlines(),
                "replica string snapshot installs compactly");
  test::Require(root->published_seq == 99, "replica snapshot seq preserved");
  root = cache::SlotRoot::CloneWithSeq(root.get(), 105);
  test::Require(root != nullptr && root->IsCompact() && root->published_seq == 105,
                "CloneWithSeq clones compact slot cleanly");
  root = cache::SlotRoot::UpdateDeadline(root.get(), "r1", t0 + 3'000'000);
  test::Require(root != nullptr && root->IsCompact(), "UpdateDeadline keeps compact slot compact");
  test::Require(
      cache::SlotRoot::LookupMeta(root.get(), "r1", cache::SlotRoot::FingerprintForKey("r1"), t0)
              .deadline_us == t0 + 3'000'000,
      "UpdateDeadline updates compact slot deadline");
  root = cache::SlotRoot::EraseExpired(root.get(), 106, cache::PackedString("r1"), t0 + 4'000'000);
  test::Require(root != nullptr && root->IsCompact(),
                "EraseExpired deletes expired key directly from compact slot");
  test::Require(!cache::SlotRoot::IsLive(root.get(), "r1", cache::SlotRoot::FingerprintForKey("r1"),
                                         t0 + 4'000'000) &&
                    cache::SlotRoot::IsLive(
                        root.get(), "r2", cache::SlotRoot::FingerprintForKey("r2"), t0 + 4'000'000),
                "non-expired sibling key remains live after compact expiry");

  // 2. Integrated CacheEngine verification of the same expiry/snapshot/deadline lifecycle.
  cache::CacheEngine engine;
  const std::size_t r1_slot = common::SlotForKey("r1");
  engine.InstallSlotReplicaSnapshot(r1_slot, snap_map, 99);
  test::Require(engine.SlotPublishedSeq(r1_slot) == 99, "engine replica snapshot seq preserved");
  engine.MarkSlotReplicaAppliedSeq(r1_slot, 105);
  test::Require(engine.SlotPublishedSeq(r1_slot) == 105, "engine applied seq advances");
  engine.SetSlotReplicaDeadline(r1_slot, "r1", t0 + 3'000'000);
  test::Require(engine.DeleteExpiredInSlot(r1_slot, 10, t0 + 2'000'000) == 0,
                "not yet expiring before min deadline");
  test::Require(engine.DeleteExpiredInSlot(r1_slot, 10, t0 + 4'000'000) == 1,
                "engine deletes expired key from compact slot");
  const auto remaining_snap = engine.SnapshotSlot(r1_slot);
  test::Require(remaining_snap.map.FindAs(std::string_view("r1")) == nullptr &&
                    remaining_snap.map.FindAs(std::string_view("r2")) != nullptr,
                "non-expired sibling key survives engine compact expiry");
}

CACHE_TEST(MutateCommandKeyNormalizesBinlogViewsAcrossSmallWideAndSpop) {
  cache::CacheEngine engine;
  command::CommandDispatcher dispatcher;
  constexpr std::uint64_t t0 = 1'000'000;

  // Lowercase command name is uppercased into binlog without heap BinlogRecord round-trip.
  (void)test::Exec(dispatcher, engine, t0, {"hset", "h_norm", "f1", "v1"});
  auto hlogs = engine.CopySlotLogsAfter(common::SlotForKey("h_norm"), 0, 10);
  test::Require(
      hlogs.size() == 1 && hlogs[0].args == std::vector<std::string>{"HSET", "h_norm", "f1", "v1"},
      "lowercase HSET logs uppercase command views");

  // Wide command (> 16 args) exercises vector view path cleanly.
  std::vector<std::string> wide = {"hset", "h_wide"};
  for (int i = 0; i < 10; ++i) {
    wide.push_back("f" + std::to_string(i));
    wide.push_back("v" + std::to_string(i));
  }
  (void)test::Exec(dispatcher, engine, t0, wide);
  auto wlogs = engine.CopySlotLogsAfter(common::SlotForKey("h_wide"), 0, 10);
  test::Require(wlogs.size() == 1 && wlogs[0].args.size() == wide.size() &&
                    wlogs[0].args[0] == "HSET" && wlogs[0].args.back() == "v9",
                "wide >16-arg command logs exact uppercase views");

  // Partial SPOP logs deterministic SREM for the popped members, and emptying SPOP logs DEL.
  std::vector<std::string> sadd = {"SADD", "s_pop"};
  for (int i = 0; i < 20; ++i) sadd.push_back("m" + std::to_string(i));
  (void)test::Exec(dispatcher, engine, t0, sadd);
  const auto popped16 = test::Exec(dispatcher, engine, t0, {"SPOP", "s_pop", "16"});
  test::Require(popped16.type == test::ResponseType::kArray && popped16.elements.size() == 16,
                "SPOP pops 16 members");
  const auto popped_rest = test::Exec(dispatcher, engine, t0, {"SPOP", "s_pop", "10"});
  test::Require(popped_rest.type == test::ResponseType::kArray && popped_rest.elements.size() == 4,
                "SPOP pops remaining 4 members");
  auto slogs = engine.CopySlotLogsAfter(common::SlotForKey("s_pop"), 1, 10);
  test::Require(slogs.size() == 2, "two SPOP logs recorded");
  test::Require(
      slogs[0].args.size() == 18 && slogs[0].args[0] == "SREM" && slogs[0].args[1] == "s_pop",
      "partial >14 SPOP logs deterministic SREM");
  test::Require(slogs[1].args == std::vector<std::string>{"DEL", "s_pop"},
                "emptying SPOP logs DEL");
}

CACHE_TEST(EbrDomainReclaimStepAdvancesOneEpochAndHandlesOrphans) {
  std::atomic<int> destroyed{0};
  auto deleter = [](void* ptr) {
    static_cast<std::atomic<int>*>(ptr)->fetch_add(1, std::memory_order_relaxed);
  };

  cache::EbrDomain domain;
  // Empty domain is a fast no-op.
  domain.ReclaimStep();
  test::Require(destroyed.load(std::memory_order_relaxed) == 0, "empty ReclaimStep is a no-op");

  // Active reader pins epoch advancement so retired items wait until reader exits.
  std::atomic<bool> reader_entered{false};
  std::atomic<bool> release_reader{false};
  std::thread reader([&]() {
    cache::EbrGuard guard(domain);
    reader_entered.store(true, std::memory_order_release);
    while (!release_reader.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });
  while (!reader_entered.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  for (int i = 0; i < 4; ++i) domain.Retire(&destroyed, deleter);
  for (int step = 0; step < 4; ++step) domain.ReclaimStep();
  test::Require(destroyed.load(std::memory_order_relaxed) == 0,
                "active EBR reader prevents ReclaimStep from reclaiming pinned items");

  release_reader.store(true, std::memory_order_release);
  reader.join();

  // Reader pinned epoch at E+1 after first step; two more steps reach E+3 and reclaim.
  domain.ReclaimStep();
  test::Require(destroyed.load(std::memory_order_relaxed) == 0,
                "ReclaimStep advances only one epoch per call");
  domain.ReclaimStep();
  test::Require(destroyed.load(std::memory_order_relaxed) == 4,
                "ReclaimStep reclaims items once 3 epochs have elapsed");

  // Without active readers, a fresh batch takes exactly 3 ReclaimStep calls.
  for (int i = 0; i < 5; ++i) domain.Retire(&destroyed, deleter);
  domain.ReclaimStep();
  domain.ReclaimStep();
  test::Require(destroyed.load(std::memory_order_relaxed) == 4,
                "two ReclaimStep calls are not yet enough to reclaim new batch");
  domain.ReclaimStep();
  test::Require(destroyed.load(std::memory_order_relaxed) == 9,
                "third ReclaimStep call reclaims new batch");

  // Exiting worker flushes items to orphaned_; ReclaimStep drains them across 3 steps.
  std::thread orphan_worker([&]() {
    for (int i = 0; i < 3; ++i) domain.Retire(&destroyed, deleter);
  });
  orphan_worker.join();
  domain.ReclaimStep();
  domain.ReclaimStep();
  test::Require(destroyed.load(std::memory_order_relaxed) == 9,
                "orphaned items respect 3-epoch grace period under ReclaimStep");
  domain.ReclaimStep();
  test::Require(destroyed.load(std::memory_order_relaxed) == 12,
                "ReclaimStep drains orphaned items after grace period");
  domain.ReclaimStep();
  test::Require(destroyed.load(std::memory_order_relaxed) == 12,
                "subsequent ReclaimStep is a clean no-op once empty");
}
