#include <array>
#include <atomic>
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
#include "cache/hash_slot.h"
#include "command/command_dispatcher.h"
#include "common/hash.h"
#include "repl/snapshot_codec.h"
#include "resp_test_utils.h"

namespace {

struct BoundSlotFixture {
  // Destruction order (reverse): slot frees live root before root/ebr are destroyed.
  cache::EbrDomain ebr;
  std::atomic<const cache::SlotRoot*> root{nullptr};
  cache::HashSlot slot;

  BoundSlotFixture() { slot.Bind(&root, &ebr); }

  std::optional<cache::RedisObject> Get(std::string_view key, std::uint64_t now_us) const {
    const auto snap = slot.Snapshot();
    const cache::RedisObject* found = snap.map.FindAs(key);
    if (found == nullptr || found->IsExpired(now_us)) return std::nullopt;
    return *found;
  }
};

}  // namespace

CACHE_TEST(Fnva64MatchesKnownVector) {
  test::Require(common::Fnva64("hello") == 0xa430d84680aabd0bULL, "FNV-1a hash vector for hello");
}

CACHE_TEST(HashSlotPublishesWriteAndBinlogAtomically) {
  BoundSlotFixture fixture;
  cache::HashSlot& slot = fixture.slot;
  const std::uint64_t now_us = 1000;

  cache::BinlogRecord record;
  record.args = {"SET", "key", "value"};

  const bool changed = slot.MutateKey(
      "key",
      [](const cache::RedisObject*) {
        return cache::MutationResult{true, cache::RedisObject::MakeString("value")};
      },
      [&]() { return std::move(record); }, now_us);
  test::Require(changed, "SET changes slot");
  test::Require(slot.PublishedSeq() == 1, "first write seq is 1");

  auto read = fixture.Get("key", now_us);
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
  BoundSlotFixture fixture;
  cache::HashSlot& slot = fixture.slot;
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

  test::Require(!fixture.Get("old", now_us).has_value(), "old value is replaced by snapshot");
  auto fresh = fixture.Get("fresh", now_us);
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

  auto fresh = test::GetObject(engine, "fresh", 1000);
  test::Require(fresh.has_value() && fresh->StringValue() != nullptr,
                "engine snapshot value exists");
  test::RequireEqual(fresh->StringValue()->ToString(), "from-engine", "engine snapshot value");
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
  BoundSlotFixture fixture;
  cache::HashSlot& slot = fixture.slot;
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

CACHE_TEST(HashSlotSetOverwritingExpiredKeyTreatsExpiredAsMissing) {
  BoundSlotFixture fixture;
  cache::HashSlot& slot = fixture.slot;
  cache::BinlogRecord r1;
  r1.args = {"SET", "k", "v1"};
  const bool first = slot.MutateKey(
      "k",
      [](const cache::RedisObject* existing) {
        test::Require(existing == nullptr, "initial set sees no existing object");
        return cache::MutationResult{true, cache::RedisObject::MakeString("v1").WithDeadline(200)};
      },
      [&]() { return std::move(r1); }, 100);
  test::Require(first && slot.PublishedSeq() == 1, "initial set commits");

  cache::BinlogRecord r2;
  r2.args = {"SET", "k", "v2"};
  const bool second = slot.MutateKey(
      "k",
      [](const cache::RedisObject* existing) {
        test::Require(existing == nullptr, "overwriting expired key sees no live object");
        return cache::MutationResult{true, cache::RedisObject::MakeString("v2")};
      },
      [&]() { return std::move(r2); }, 300);
  test::Require(second && slot.PublishedSeq() == 2, "overwriting expired key commits");
  const auto updated = fixture.Get("k", 300);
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

  for (auto& buffer : buffers) {
    cache::BinlogRecord record;
    record.seq = 1;
    record.args = {"SET", "k", std::string(2048, 'x')};
    buffer.Append(record);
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

  for (auto& buffer : buffers) {
    cache::BinlogRecord record;
    record.seq = 2;
    record.args = {"SET", "k", "v2"};
    buffer.Append(record);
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

  cache::BinlogRecord r3;
  r3.seq = 3;
  r3.args = {"SET", "k", "v3"};
  cache::BinlogRecord r4;
  r4.seq = 4;
  r4.args = {"SET", "k", "v4"};
  buffers[0].Append(r3);
  buffers[0].Append(r4);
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
      const auto snap = engine.SlotById(slot0).Snapshot();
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
  BoundSlotFixture fixture;
  cache::HashSlot& slot = fixture.slot;
  constexpr std::uint64_t t0 = 1'000'000;
  auto require_string = [&](std::string_view key, std::string_view expected, std::string_view msg) {
    const auto got = fixture.Get(key, t0);
    test::Require(got.has_value() && got->StringValue() != nullptr, msg);
    test::RequireEqual(got->StringValue()->ToString(), expected, msg);
  };

  // Single string write stays compact.
  slot.SetPlainString("k1", "value-larger-than-14-bytes", t0,
                      cache::compact_slot::FingerprintForKey("k1"));
  test::Require(slot.PublishedSeq() == 1, "first compact string write advances seq");
  require_string("k1", "value-larger-than-14-bytes", "first compact string write stores value");
  test::Require(fixture.root.load()->IsCompact(), "single-key string slot uses CompactSlotRoot");
  test::Require(!fixture.root.load()->HasDeadlines(), "no deadlines keeps compact header tight");

  // Expire sets deadline on compact slot and updates HasExpiringKeys.
  test::Require(slot.Expire("k1", 2, t0), "expire updates compact slot");
  test::Require(fixture.root.load()->IsCompact() && fixture.root.load()->HasDeadlines(),
                "compact slot tracks deadlines inline");
  test::Require(!slot.HasExpiringKeys(t0 + 1'000'000), "not yet expiring");
  test::Require(slot.HasExpiringKeys(t0 + 2'000'000), "expiring at deadline");

  // Delete last key preserves published_seq via empty CompactSlotRoot.
  test::Require(slot.Del("k1", t0), "delete removes key");
  test::Require(slot.PublishedSeq() == 3, "published_seq preserved after deleting last key");
  test::Require(fixture.root.load() != nullptr && fixture.root.load()->IsCompact(),
                "empty slot with seq > 0 remains compact");
  test::Require(!fixture.Get("k1", t0).has_value(), "deleted key is gone");

  // Oversized string (> 4096 B) promotes cleanly to TreeSlotRoot without losing prior keys.
  slot.SetPlainString("small", "tiny", t0, cache::compact_slot::FingerprintForKey("small"));
  const std::string huge(5000, 'H');
  slot.SetPlainString("huge", huge, t0, cache::compact_slot::FingerprintForKey("huge"));
  test::Require(!fixture.root.load()->IsCompact(), "oversized value promotes to TreeSlotRoot");
  require_string("small", "tiny", "existing key preserved on promotion");
  require_string("huge", huge, "oversized value readable after promotion");

  // Replica snapshot of pure strings installs directly as CompactSlotRoot.
  cache::ObjectMap snap_map;
  snap_map = snap_map.Set(cache::PackedString("r1"), cache::RedisObject::MakeString("rv1"));
  snap_map = snap_map.Set(cache::PackedString("r2"),
                          cache::RedisObject::MakeString("rv2").WithDeadline(t0 + 5'000'000));
  slot.InstallReplicaSnapshot(snap_map, 99);
  test::Require(fixture.root.load()->IsCompact() && fixture.root.load()->HasDeadlines(),
                "replica string snapshot installs compactly");
  test::Require(slot.PublishedSeq() == 99, "replica snapshot seq preserved");
  slot.MarkReplicaAppliedSeq(105);
  test::Require(fixture.root.load()->IsCompact() && slot.PublishedSeq() == 105,
                "MarkReplicaAppliedSeq clones compact slot cleanly");
  slot.SetReplicaDeadline("r1", t0 + 3'000'000);
  test::Require(fixture.Get("r1", t0)->DeadlineUs() == t0 + 3'000'000,
                "SetReplicaDeadline updates compact slot deadline");
  test::Require(slot.DeleteExpired(10, t0 + 4'000'000) == 1,
                "DeleteExpired deletes expired key directly from compact slot");
  test::Require(!fixture.Get("r1", t0 + 4'000'000).has_value() &&
                    fixture.Get("r2", t0 + 4'000'000).has_value(),
                "non-expired sibling key remains live after compact expiry");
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
