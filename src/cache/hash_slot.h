#pragma once

#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/binlog.h"
#include "cache/ebr.h"
#include "cache/redis_object.h"
#include "cache/slot_root.h"
#include "common/safety_annotations.h"

namespace cache {

struct SlotSnapshot {
  ObjectMap map;
  std::uint64_t published_seq = 0;
};

class alignas(64) HashSlot {
 public:
  HashSlot();
  ~HashSlot();

  HashSlot(const HashSlot&) = delete;
  HashSlot& operator=(const HashSlot&) = delete;
  HashSlot(HashSlot&&) = delete;
  HashSlot& operator=(HashSlot&&) = delete;

  // Binds this cold slot to an external hot root pointer, shared EBR domain,
  // and optional engine-wide expiring-key hint. Must be called before use.
  void Bind(std::atomic<const SlotRoot*>* external_root, EbrDomain* ebr,
            std::atomic<bool>* any_expiring = nullptr) noexcept;

  void SetPlainString(std::string_view key, std::string_view value, std::uint64_t now_us,
                      std::uint8_t fp);
  void SetPlainString(std::string_view key, std::string_view value, std::uint64_t now_us) {
    SetPlainString(key, value, now_us, SlotRoot::FingerprintForKey(key));
  }

  // Visits every non-expired key and its object type without materializing an
  // ObjectMap for compact slots. Callback views are valid only during each call.
  template <typename Visitor>
  void ForEachLiveKeyType(std::uint64_t now_us, Visitor&& visitor) const {
    std::optional<ObjectMap> pinned_map;
    {
      EbrGuard guard(Domain());
      const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
      pinned_map = SlotRoot::TryVisitCompactOrPinMap(root, now_us, visitor);
    }
    if (!pinned_map) return;
    pinned_map->ForEach([&](const PackedString& key, const RedisObject& object) {
      if (!object.IsExpired(now_us)) visitor(key.View(), object.Type());
    });
  }

  template <typename Mutator, typename RecordBuilder>
  bool MutateKey(std::string_view key, Mutator&& mutator, RecordBuilder&& build_record,
                 std::uint64_t now_us) {
    common::MutexLock write_lock(write_mutex_);
    const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
    const std::uint64_t next_seq = slot_seq_ + 1;
    SlotMutationOutcome outcome =
        SlotRoot::TransformKey(current, next_seq, key, now_us, std::forward<Mutator>(mutator));
    if (!outcome.changed) return false;

    BinlogRecord record;
    if (log_writes_) {
      record = outcome.record ? std::move(*outcome.record) : build_record();
    }
    CommitRootUnlocked(std::move(outcome.next_root), next_seq, std::move(record), now_us,
                       outcome.deadline_us);
    return true;
  }

  bool HasExpiringKeys(std::uint64_t now_us) const noexcept {
    const std::uint64_t min_dl = min_deadline_us_.load(std::memory_order_acquire);
    return min_dl != 0 && now_us >= min_dl;
  }

  bool Del(std::string_view key, std::uint64_t now_us);
  std::size_t DeleteExpired(std::size_t max_keys, std::uint64_t now_us);
  bool Expire(std::string_view key, std::int64_t seconds, std::uint64_t now_us);
  SlotSnapshot Snapshot() const;
  std::uint64_t PublishedSeq() const;
  void InstallReplicaSnapshot(ObjectMap map, std::uint64_t seq);
  void MarkReplicaAppliedSeq(std::uint64_t seq);
  void SetLogWrites(bool enabled);
  void SetReplicaDeadline(std::string_view key, std::uint64_t deadline_us);
  std::vector<BinlogRecord> CopyLogsAfter(
      std::uint64_t seq, std::size_t limit,
      std::size_t max_bytes = std::numeric_limits<std::size_t>::max()) const;
  std::pair<std::uint64_t, std::uint64_t> RetainedLogSeqRange() const;
  std::size_t RetainedLogBytes() const;
  std::size_t AckLogsThroughAndCountBytes(std::uint64_t seq);
  void AckLogsThrough(std::uint64_t seq) { (void)AckLogsThroughAndCountBytes(seq); }

 private:
  EbrDomain& Domain() const noexcept { return *ebr_; }
  void PublishRootUnlocked(const SlotRoot* next_root) CACHE_REQUIRES(write_mutex_);
  void FinalizeCommitUnlocked(UniqueSlotRoot next_root, std::uint64_t next_seq,
                              std::uint64_t deadline_us) CACHE_REQUIRES(write_mutex_);
  void CommitRootUnlocked(UniqueSlotRoot next_root, std::uint64_t next_seq, BinlogRecord record,
                          std::uint64_t now_us, std::uint64_t deadline_us)
      CACHE_REQUIRES(write_mutex_);
  void CommitRootWithViewsUnlocked(UniqueSlotRoot next_root, std::uint64_t next_seq,
                                   std::span<const std::string_view> log_views,
                                   std::uint64_t now_us, std::uint64_t deadline_us)
      CACHE_REQUIRES(write_mutex_);
  void RecordDeadlineUnlocked(std::uint64_t deadline_us) noexcept CACHE_REQUIRES(write_mutex_);
  void RefreshMinDeadlineUnlocked() noexcept CACHE_REQUIRES(write_mutex_);

  mutable common::Mutex write_mutex_;
  BinlogBuffer binlog_buffer_ CACHE_GUARDED_BY(write_mutex_);
  std::uint64_t slot_seq_ CACHE_GUARDED_BY(write_mutex_) = 0;
  std::atomic<const SlotRoot*>* root_ptr_ = nullptr;
  EbrDomain* ebr_ = nullptr;
  std::atomic<bool>* any_expiring_ = nullptr;
  std::atomic<std::uint64_t> min_deadline_us_{0};
  std::atomic<std::size_t> retained_log_bytes_{0};
  bool log_writes_ CACHE_GUARDED_BY(write_mutex_) = true;
};

}  // namespace cache
