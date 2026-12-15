#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/binlog.h"
#include "cache/ebr.h"
#include "cache/redis_object.h"
#include "cache/slot_root.h"

namespace cache {

struct SlotSnapshot {
  ObjectMap map;
  std::uint64_t published_seq = 0;
};

enum class StringLookupStatus : std::uint8_t { kFound, kNotFound, kWrongType };

class HashSlot {
 public:
  HashSlot();
  ~HashSlot();

  HashSlot(const HashSlot&) = delete;
  HashSlot& operator=(const HashSlot&) = delete;
  HashSlot(HashSlot&&) = delete;
  HashSlot& operator=(HashSlot&&) = delete;

  // Binds this cold slot to an external hot root pointer and shared EBR domain
  // owned by CacheEngine. Must be called before concurrent access.
  void Bind(std::atomic<const SlotRoot*>* external_root, EbrDomain* ebr) noexcept;

  template <typename Fn>
  static StringLookupStatus VisitStringInRoot(const SlotRoot* root, std::string_view key,
                                              std::uint64_t now_us, Fn&& fn) {
    if (root == nullptr) return StringLookupStatus::kNotFound;
    const RedisObject* found = root->map.FindAs(key);
    if (found == nullptr || found->IsExpired(now_us)) return StringLookupStatus::kNotFound;
    const PackedString* str = found->StringValue();
    if (found->Type() != RedisObjectType::kString || str == nullptr) {
      return StringLookupStatus::kWrongType;
    }
    fn(str->View());
    return StringLookupStatus::kFound;
  }

  std::optional<RedisObject> Get(std::string_view key, std::uint64_t now_us) const;

  // Lock-free string lookup protected by EBR. Invokes `fn(std::string_view)`
  // directly when `key` resolves to a live string; the view remains valid for
  // the duration of `fn`.
  template <typename Fn>
  StringLookupStatus VisitString(std::string_view key, std::uint64_t now_us, Fn&& fn) const {
    EbrGuard guard(Domain());
    const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
    return VisitStringInRoot(root, key, now_us, std::forward<Fn>(fn));
  }

  WriteResult SetPlainString(std::string_view key, std::string_view value, std::uint64_t now_us);
  // Visitor references are valid only for the duration of each callback.
  void ForEachLiveObject(
      std::uint64_t now_us,
      const std::function<void(const PackedString&, const RedisObject&)>& visitor) const;

  template <typename Mutator, typename RecordBuilder>
  WriteResult MutateKey(std::string_view key, Mutator&& mutator, RecordBuilder&& build_record,
                        std::uint64_t now_us) {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
    const RedisObject* found = current != nullptr ? current->map.FindAs(key) : nullptr;
    const RedisObject* live = (found != nullptr && !found->IsExpired(now_us)) ? found : nullptr;
    const bool had_existing = live != nullptr;

    MutationResult mutation = mutator(live);
    if (!mutation.changed) {
      return WriteResult{false, false, slot_seq_};
    }

    const auto deadline_us = mutation.object ? mutation.object->DeadlineUs() : 0;
    ObjectMap next_map;
    if (mutation.object.has_value()) {
      next_map = current != nullptr ? current->map.SetAs(key, std::move(*mutation.object))
                                    : ObjectMap{}.SetAs(key, std::move(*mutation.object));
    } else {
      auto erased = (had_existing && current != nullptr) ? current->map.EraseAs(key) : std::nullopt;
      if (!erased) return WriteResult{false, false, slot_seq_};
      next_map = std::move(*erased);
    }

    BinlogRecord record;
    if (log_writes_) {
      record = mutation.record ? std::move(*mutation.record) : build_record();
    }
    const std::uint64_t next_seq =
        CommitUnlocked(std::move(next_map), std::move(record), now_us, deadline_us);
    return WriteResult{true, !had_existing && mutation.object.has_value(), next_seq};
  }

  WriteResult Del(std::string_view key, std::uint64_t now_us);
  std::size_t DeleteExpired(std::size_t max_keys, std::uint64_t now_us);
  bool Expire(std::string_view key, std::int64_t seconds, std::uint64_t now_us);
  std::int64_t Ttl(std::string_view key, std::uint64_t now_us) const;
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
  EbrDomain& Domain() const noexcept { return ebr_ != nullptr ? *ebr_ : DefaultEbrDomain(); }
  ObjectMap SnapshotMap() const;
  void PublishRootUnlocked(const SlotRoot* next_root);
  std::uint64_t CommitUnlocked(ObjectMap next_map, BinlogRecord record, std::uint64_t now_us,
                               std::uint64_t deadline_us);

  mutable std::mutex write_mutex_;
  BinlogBuffer binlog_buffer_;
  std::uint64_t slot_seq_ = 0;
  bool log_writes_ = true;
  std::atomic<const SlotRoot*> local_root_{nullptr};
  std::atomic<const SlotRoot*>* root_ptr_ = &local_root_;
  EbrDomain* ebr_ = nullptr;
};

}  // namespace cache
