#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/binlog.h"
#include "cache/ebr.h"
#include "cache/redis_object.h"
#include "cache/slot_root.h"
#include "common/hash.h"
#include "common/safety_annotations.h"

namespace cache {

struct SlotSnapshot {
  ObjectMap map;
  std::uint64_t published_seq = 0;
};

// Consistent view of how a follower positioned at `after_seq` can catch up on a
// slot: either stream `records` (contiguous from after_seq + 1, all <=
// published_seq) or install a snapshot because the retained log cannot resume.
struct SlotBacklog {
  std::uint64_t published_seq = 0;
  bool need_snapshot = false;
  std::vector<BinlogRecord> records;
};

class CacheEngine {
 public:
  CacheEngine();
  ~CacheEngine();

  CacheEngine(const CacheEngine&) = delete;
  CacheEngine& operator=(const CacheEngine&) = delete;
  CacheEngine(CacheEngine&&) = delete;
  CacheEngine& operator=(CacheEngine&&) = delete;

  // Zero-copy lock-free string visit under EbrGuard.
  template <typename Fn>
  StringLookupStatus VisitString(std::string_view key, std::uint64_t now_us, Fn&& fn) const {
    EbrGuard guard(ebr_);
    const std::uint64_t h = common::Fnva64(key);
    const SlotRoot* root = hot_roots_[static_cast<std::size_t>(h % common::kSlotCount)].load(
        std::memory_order_acquire);
    return SlotRoot::VisitString(root, key, SlotRoot::Fingerprint(h), now_us, std::forward<Fn>(fn));
  }

  // Zero-copy lock-free collection visit (Hash/Set/ZSet) under EbrGuard.
  // Calls fn(ptr, wrong_type) without materializing any temporary RedisObject.
  template <typename Getter, typename Fn>
  decltype(auto) VisitCollection(std::string_view key, std::uint64_t now_us, Getter getter,
                                 Fn&& fn) const {
    EbrGuard guard(ebr_);
    const std::uint64_t h = common::Fnva64(key);
    const SlotRoot* root = hot_roots_[static_cast<std::size_t>(h % common::kSlotCount)].load(
        std::memory_order_acquire);
    return SlotRoot::VisitCollection(root, key, SlotRoot::Fingerprint(h), now_us, getter,
                                     std::forward<Fn>(fn));
  }

  using ObjectMeta = SlotObjectMeta;

  ObjectMeta LookupMeta(std::string_view key, std::uint64_t now_us) const {
    EbrGuard guard(ebr_);
    const std::uint64_t h = common::Fnva64(key);
    const SlotRoot* root = hot_roots_[static_cast<std::size_t>(h % common::kSlotCount)].load(
        std::memory_order_acquire);
    return SlotRoot::LookupMeta(root, key, SlotRoot::Fingerprint(h), now_us);
  }

  // Single-guard existence check across multiple keys (used by EXISTS).
  std::int64_t CountLiveKeys(std::span<const std::string_view> keys, std::uint64_t now_us) const {
    if (keys.empty()) return 0;
    EbrGuard guard(ebr_);
    std::int64_t live = 0;
    for (std::string_view key : keys) {
      const std::uint64_t h = common::Fnva64(key);
      const SlotRoot* root = hot_roots_[static_cast<std::size_t>(h % common::kSlotCount)].load(
          std::memory_order_acquire);
      if (SlotRoot::IsLive(root, key, SlotRoot::Fingerprint(h), now_us)) ++live;
    }
    return live;
  }

  // Pipelined lock-free batch string lookup. Enters EBR once per batch and
  // prefetches the L2-resident hot_roots_ array and SlotRoot headers across a
  // 32-key window to overlap memory latency before probing slots in order.
  template <typename Fn>
  void GetBatchVisit(std::span<const std::string_view> keys, std::uint64_t now_us, Fn&& fn) const {
    const std::size_t count = keys.size();
    if (count == 0) [[unlikely]] {
      return;
    }
    EbrGuard guard(ebr_);
    if (count == 1) {
      const std::uint64_t h = common::Fnva64(keys[0]);
      const SlotRoot* root = hot_roots_[static_cast<std::size_t>(h % common::kSlotCount)].load(
          std::memory_order_acquire);
      const auto status = SlotRoot::VisitString(
          root, keys[0], SlotRoot::Fingerprint(h), now_us,
          [&](std::string_view val) { fn(std::size_t{0}, StringLookupStatus::kFound, val); });
      if (status != StringLookupStatus::kFound) [[unlikely]] {
        fn(std::size_t{0}, status, std::string_view{});
      }
      return;
    }

    constexpr std::size_t kChunk = 32;
    std::array<std::size_t, kChunk> slot_ids;
    std::array<std::uint8_t, kChunk> fps;
    std::array<const SlotRoot*, kChunk> roots;

    for (std::size_t base = 0; base < count; base += kChunk) {
      const std::size_t n = std::min(kChunk, count - base);

      std::size_t i = 0;
      for (; i + 4 <= n; i += 4) {
        const std::uint64_t h0 = common::Fnva64(keys[base + i]);
        const std::uint64_t h1 = common::Fnva64(keys[base + i + 1]);
        const std::uint64_t h2 = common::Fnva64(keys[base + i + 2]);
        const std::uint64_t h3 = common::Fnva64(keys[base + i + 3]);
        const std::size_t s0 = static_cast<std::size_t>(h0 % common::kSlotCount);
        const std::size_t s1 = static_cast<std::size_t>(h1 % common::kSlotCount);
        const std::size_t s2 = static_cast<std::size_t>(h2 % common::kSlotCount);
        const std::size_t s3 = static_cast<std::size_t>(h3 % common::kSlotCount);
        slot_ids[i] = s0;
        slot_ids[i + 1] = s1;
        slot_ids[i + 2] = s2;
        slot_ids[i + 3] = s3;
        fps[i] = SlotRoot::Fingerprint(h0);
        fps[i + 1] = SlotRoot::Fingerprint(h1);
        fps[i + 2] = SlotRoot::Fingerprint(h2);
        fps[i + 3] = SlotRoot::Fingerprint(h3);
        __builtin_prefetch(&hot_roots_[s0], 0, 3);
        __builtin_prefetch(&hot_roots_[s1], 0, 3);
        __builtin_prefetch(&hot_roots_[s2], 0, 3);
        __builtin_prefetch(&hot_roots_[s3], 0, 3);
      }
      for (; i < n; ++i) {
        const std::uint64_t h = common::Fnva64(keys[base + i]);
        const std::size_t s = static_cast<std::size_t>(h % common::kSlotCount);
        slot_ids[i] = s;
        fps[i] = SlotRoot::Fingerprint(h);
        __builtin_prefetch(&hot_roots_[s], 0, 3);
      }

      for (std::size_t j = 0; j < n; ++j) {
        const SlotRoot* root = hot_roots_[slot_ids[j]].load(std::memory_order_acquire);
        roots[j] = root;
        if (root != nullptr) __builtin_prefetch(root, 0, 3);
      }

      for (std::size_t j = 0; j < n; ++j) {
        const std::size_t idx = base + j;
        const auto status = SlotRoot::VisitString(
            roots[j], keys[idx], fps[j], now_us,
            [&](std::string_view val) { fn(idx, StringLookupStatus::kFound, val); });
        if (status != StringLookupStatus::kFound) [[unlikely]] {
          fn(idx, status, std::string_view{});
        }
      }
    }
  }

  // Visits every non-expired key and its object type in `slot_id` without
  // materializing an ObjectMap for compact slots. Callback views are valid only
  // during each call.
  template <typename Visitor>
  void ForEachLiveKeyTypeInSlot(std::size_t slot_id, std::uint64_t now_us,
                                Visitor&& visitor) const {
    CheckSlotId(slot_id);
    std::optional<ObjectMap> pinned_map;
    {
      EbrGuard guard(ebr_);
      const SlotRoot* root = hot_roots_[slot_id].load(std::memory_order_acquire);
      pinned_map = SlotRoot::TryVisitCompactOrPinMap(root, now_us, visitor);
    }
    if (!pinned_map) return;
    pinned_map->ForEach([&](const PackedString& key, const RedisObject& object) {
      if (!object.IsExpired(now_us)) visitor(key.View(), object.Type());
    });
  }

  // Serializes mutation of `key` under its slot write lock. When the mutator
  // reports a change and binlogging is enabled on the slot, invokes `emit_log`
  // with a sink taking `std::span<const std::string_view>` before publishing
  // the new immutable SlotRoot.
  template <typename Mutator, typename LogEmitter>
  bool MutateKey(std::string_view key, Mutator&& mutator, LogEmitter&& emit_log,
                 std::uint64_t now_us) {
    const std::size_t slot_id = common::SlotForKey(key);
    ColdSlot& slot = slots_[slot_id];
    std::atomic<const SlotRoot*>& hot_root = hot_roots_[slot_id];
    common::MutexLock write_lock(slot.write_mutex);
    const SlotRoot* current = hot_root.load(std::memory_order_relaxed);
    const std::uint64_t next_seq = slot.slot_seq + 1;
    SlotMutationOutcome outcome =
        SlotRoot::TransformKey(current, next_seq, key, now_us, std::forward<Mutator>(mutator));
    if (!outcome.changed) return false;

    if (slot.log_writes) {
      const BinlogRecordMeta meta{
          .seq = next_seq, .written_at_us = now_us, .deadline_us = outcome.deadline_us};
      emit_log(MakeBinlogSinkUnlocked(slot, meta));
      slot.retained_log_bytes.store(slot.binlog_buffer.RetainedBytes(), std::memory_order_release);
    }
    FinalizeCommitUnlocked(slot, hot_root, std::move(outcome.next_root), next_seq,
                           outcome.deadline_us);
    return true;
  }

  void SetPlainString(std::string_view key, std::string_view value, std::uint64_t now_us);
  bool Del(std::string_view key, std::uint64_t now_us);
  bool Expire(std::string_view key, std::int64_t seconds, std::uint64_t now_us);
  std::size_t DeleteExpiredInSlot(std::size_t slot_id, std::size_t max_keys, std::uint64_t now_us);
  std::size_t SweepExpiredSlots(std::size_t max_slots, std::uint64_t now_us);

  SlotSnapshot SnapshotSlot(std::size_t slot_id) const;
  std::uint64_t SlotPublishedSeq(std::size_t slot_id) const;
  // Reads the published seq, resumability and up to `limit` records (bounded by
  // `max_bytes`, always at least one record) under a single slot lock. Caught-up
  // followers and slots without retained logs are answered lock-free.
  SlotBacklog ReadSlotBacklog(std::size_t slot_id, std::uint64_t after_seq, std::size_t limit,
                              std::size_t max_bytes) const;
  std::vector<BinlogRecord> CopySlotLogsAfter(
      std::size_t slot_id, std::uint64_t seq, std::size_t limit,
      std::size_t max_bytes = std::numeric_limits<std::size_t>::max()) const;
  std::pair<std::uint64_t, std::uint64_t> SlotRetainedLogSeqRange(std::size_t slot_id) const;
  std::size_t SlotRetainedLogBytes(std::size_t slot_id) const;
  std::size_t AckSlotLogsThroughAndCountBytes(std::size_t slot_id, std::uint64_t seq);
  void AckSlotLogsThrough(std::size_t slot_id, std::uint64_t seq) {
    (void)AckSlotLogsThroughAndCountBytes(slot_id, seq);
  }

  void InstallSlotReplicaSnapshot(std::size_t slot_id, ObjectMap map, std::uint64_t seq);
  void MarkSlotReplicaAppliedSeq(std::size_t slot_id, std::uint64_t seq);
  void SetSlotReplicaDeadline(std::size_t slot_id, std::string_view key, std::uint64_t deadline_us);

  void SetBinlogEnabled(bool enabled);
  void DisableBinlog() { SetBinlogEnabled(false); }
  bool HasAnyExpiringKeys() const noexcept {
    return any_expiring_keys_.load(std::memory_order_acquire);
  }
  void ReclaimStep() { ebr_.ReclaimStep(); }
  void TryReclaim() { ebr_.TryReclaim(); }
  std::size_t SlotCount() const noexcept { return common::kSlotCount; }

 private:
  struct alignas(64) ColdSlot {
    mutable common::Mutex write_mutex;
    BinlogBuffer binlog_buffer CACHE_GUARDED_BY(write_mutex);
    std::uint64_t slot_seq CACHE_GUARDED_BY(write_mutex) = 0;
    std::atomic<std::uint64_t> min_deadline_us{0};
    std::atomic<std::size_t> retained_log_bytes{0};
    bool log_writes CACHE_GUARDED_BY(write_mutex) = true;
  };

  class BinlogSink {
   public:
    void operator()(std::span<const std::string_view> log_views) const {
      binlog_->AppendViews(meta_, log_views);
    }

   private:
    friend class CacheEngine;
    BinlogSink(BinlogBuffer* binlog, BinlogRecordMeta meta) noexcept
        : binlog_(binlog), meta_(meta) {}

    BinlogBuffer* binlog_;
    BinlogRecordMeta meta_;
  };

  static BinlogSink MakeBinlogSinkUnlocked(ColdSlot& slot, BinlogRecordMeta meta) noexcept
      CACHE_REQUIRES(slot.write_mutex) {
    return BinlogSink(&slot.binlog_buffer, meta);
  }

  static void CheckSlotId(std::size_t slot_id) {
    if (slot_id >= common::kSlotCount) throw std::out_of_range("slot_id out of range");
  }
  static bool SlotHasExpiringKeys(const ColdSlot& slot, std::uint64_t now_us) noexcept {
    const std::uint64_t min_dl = slot.min_deadline_us.load(std::memory_order_acquire);
    return min_dl != 0 && now_us >= min_dl;
  }

  void PublishRootUnlocked(std::atomic<const SlotRoot*>& hot_root, const SlotRoot* next_root);
  void RecordDeadlineUnlocked(ColdSlot& slot, std::uint64_t deadline_us) noexcept
      CACHE_REQUIRES(slot.write_mutex);
  void RefreshMinDeadlineUnlocked(ColdSlot& slot,
                                  const std::atomic<const SlotRoot*>& hot_root) noexcept
      CACHE_REQUIRES(slot.write_mutex);
  void FinalizeCommitUnlocked(ColdSlot& slot, std::atomic<const SlotRoot*>& hot_root,
                              UniqueSlotRoot next_root, std::uint64_t next_seq,
                              std::uint64_t deadline_us) CACHE_REQUIRES(slot.write_mutex);
  void CommitRootWithViewsUnlocked(ColdSlot& slot, std::atomic<const SlotRoot*>& hot_root,
                                   UniqueSlotRoot next_root, std::uint64_t next_seq,
                                   std::span<const std::string_view> log_views,
                                   std::uint64_t now_us, std::uint64_t deadline_us)
      CACHE_REQUIRES(slot.write_mutex);

  // Destruction order (reverse of declaration): ~CacheEngine() deletes live roots
  // first, then slots_ destructs cold slots, then hot_roots_ frees the 781 KiB
  // pointer table, then ebr_ drains retired roots.
  mutable EbrDomain ebr_;
  std::atomic<bool> any_expiring_keys_{false};
  std::atomic<std::size_t> expire_sweep_cursor_{0};
  std::unique_ptr<std::atomic<const SlotRoot*>[]> hot_roots_;
  std::unique_ptr<ColdSlot[]> slots_;
};

}  // namespace cache
