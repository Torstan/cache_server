#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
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

struct SlotRootDeleter {
  void operator()(const SlotRoot* ptr) const noexcept {
    DeleteSlotRoot(const_cast<SlotRoot*>(ptr));
  }
};
using UniqueSlotRoot = std::unique_ptr<const SlotRoot, SlotRootDeleter>;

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

  template <typename Fn>
  static StringLookupStatus VisitStringInRoot(const SlotRoot* root, std::string_view key,
                                              std::uint8_t fp, std::uint64_t now_us, Fn&& fn) {
    if (root == nullptr) return StringLookupStatus::kNotFound;
    if (root->IsCompact()) {
      const std::size_t idx = compact_slot::FindIndex(root, key, fp);
      if (idx == compact_slot::kNotFoundIdx) return StringLookupStatus::kNotFound;
      if (root->HasDeadlines()) {
        const std::uint64_t dl = compact_slot::Deadlines(root)[idx];
        if (dl != 0 && now_us >= dl) return StringLookupStatus::kNotFound;
      }
      const std::uint16_t* offs = compact_slot::Offsets(root);
      const char* arena = compact_slot::Arena(root);
      const std::uint16_t v0 = offs[2 * idx + 1];
      const std::uint16_t v1 = offs[2 * idx + 2];
      fn(std::string_view(arena + v0, static_cast<std::size_t>(v1 - v0)));
      return StringLookupStatus::kFound;
    }
    const auto* tree = static_cast<const TreeSlotRoot*>(root);
    const RedisObject* found = tree->map.FindAs(key);
    if (found == nullptr || found->IsExpired(now_us)) return StringLookupStatus::kNotFound;
    const PackedString* str = found->StringValue();
    if (str == nullptr) {
      return StringLookupStatus::kWrongType;
    }
    fn(str->View());
    return StringLookupStatus::kFound;
  }

  WriteResult SetPlainString(std::string_view key, std::string_view value, std::uint64_t now_us,
                             std::uint8_t fp);
  WriteResult SetPlainString(std::string_view key, std::string_view value, std::uint64_t now_us) {
    return SetPlainString(key, value, now_us, compact_slot::FingerprintForKey(key));
  }

  // Visitor references are valid only for the duration of each callback.
  void ForEachLiveObject(
      std::uint64_t now_us,
      const std::function<void(const PackedString&, const RedisObject&)>& visitor) const;

  template <typename Mutator, typename RecordBuilder>
  WriteResult MutateKey(std::string_view key, Mutator&& mutator, RecordBuilder&& build_record,
                        std::uint64_t now_us) {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
    if (current == nullptr || current->IsCompact()) {
      const std::uint8_t fp = compact_slot::FingerprintForKey(key);
      const std::size_t idx = current != nullptr ? compact_slot::FindIndex(current, key, fp)
                                                 : compact_slot::kNotFoundIdx;
      std::optional<RedisObject> existing_obj;
      const RedisObject* live = nullptr;
      if (idx != compact_slot::kNotFoundIdx) {
        const auto entry = compact_slot::EntryAt(current, idx);
        if (entry.deadline_us == 0 || now_us < entry.deadline_us) {
          existing_obj = RedisObject::MakeString(entry.value);
          if (entry.deadline_us != 0) {
            existing_obj = std::move(*existing_obj).WithDeadline(entry.deadline_us);
          }
          live = &*existing_obj;
        }
      }
      const bool had_existing = live != nullptr;
      MutationResult mutation = mutator(live);
      if (!mutation.changed) {
        return WriteResult{false, false, slot_seq_};
      }

      const std::uint64_t next_seq = slot_seq_ + 1;
      const auto deadline_us = mutation.object ? mutation.object->DeadlineUs() : 0;
      UniqueSlotRoot next_root;
      if (!mutation.object.has_value()) {
        if (!had_existing || idx == compact_slot::kNotFoundIdx) {
          return WriteResult{false, false, slot_seq_};
        }
        next_root.reset(compact_slot::EraseAt(current, next_seq, idx));
      } else if (const PackedString* str = mutation.object->StringValue(); str != nullptr) {
        next_root.reset(
            compact_slot::TryUpsert(current, next_seq, key, str->View(), deadline_us, fp));
        if (next_root == nullptr) {
          ObjectMap promoted =
              compact_slot::ToObjectMap(current).SetAs(key, std::move(*mutation.object));
          next_root.reset(new TreeSlotRoot(std::move(promoted), next_seq));
        }
      } else {
        ObjectMap promoted =
            compact_slot::ToObjectMap(current).SetAs(key, std::move(*mutation.object));
        next_root.reset(new TreeSlotRoot(std::move(promoted), next_seq));
      }

      BinlogRecord record;
      if (log_writes_) {
        record = mutation.record ? std::move(*mutation.record) : build_record();
      }
      const std::uint64_t committed = CommitRootUnlocked(std::move(next_root), next_seq,
                                                         std::move(record), now_us, deadline_us);
      return WriteResult{true, !had_existing && mutation.object.has_value(), committed};
    }

    const auto* tree = static_cast<const TreeSlotRoot*>(current);
    const RedisObject* found = tree->map.FindAs(key);
    const RedisObject* live = (found != nullptr && !found->IsExpired(now_us)) ? found : nullptr;
    const bool had_existing = live != nullptr;

    MutationResult mutation = mutator(live);
    if (!mutation.changed) {
      return WriteResult{false, false, slot_seq_};
    }

    const auto deadline_us = mutation.object ? mutation.object->DeadlineUs() : 0;
    ObjectMap next_map;
    if (mutation.object.has_value()) {
      next_map = tree->map.SetAs(key, std::move(*mutation.object));
    } else {
      auto erased = had_existing ? tree->map.EraseAs(key) : std::nullopt;
      if (!erased) return WriteResult{false, false, slot_seq_};
      next_map = std::move(*erased);
    }

    BinlogRecord record;
    if (log_writes_) {
      record = mutation.record ? std::move(*mutation.record) : build_record();
    }
    const std::uint64_t next_seq = slot_seq_ + 1;
    UniqueSlotRoot next_root(new TreeSlotRoot(std::move(next_map), next_seq));
    const std::uint64_t committed =
        CommitRootUnlocked(std::move(next_root), next_seq, std::move(record), now_us, deadline_us);
    return WriteResult{true, !had_existing && mutation.object.has_value(), committed};
  }

  bool HasExpiringKeys(std::uint64_t now_us) const noexcept {
    const std::uint64_t min_dl = min_deadline_us_.load(std::memory_order_acquire);
    return min_dl != 0 && now_us >= min_dl;
  }

  WriteResult Del(std::string_view key, std::uint64_t now_us);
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
  ObjectMap SnapshotMap() const;
  void PublishRootUnlocked(const SlotRoot* next_root);
  std::uint64_t CommitRootUnlocked(UniqueSlotRoot next_root, std::uint64_t next_seq,
                                   BinlogRecord record, std::uint64_t now_us,
                                   std::uint64_t deadline_us);
  std::uint64_t CommitRootWithViewsUnlocked(UniqueSlotRoot next_root, std::uint64_t next_seq,
                                            const std::string_view* log_views, std::size_t argc,
                                            std::uint64_t now_us, std::uint64_t deadline_us);
  void RecordDeadlineUnlocked(std::uint64_t deadline_us) noexcept;
  void RefreshMinDeadlineUnlocked() noexcept;

  mutable std::mutex write_mutex_;
  BinlogBuffer binlog_buffer_;
  std::uint64_t slot_seq_ = 0;
  std::atomic<const SlotRoot*>* root_ptr_ = nullptr;
  EbrDomain* ebr_ = nullptr;
  std::atomic<bool>* any_expiring_ = nullptr;
  std::atomic<std::uint64_t> min_deadline_us_{0};
  std::atomic<std::size_t> retained_log_bytes_{0};
  bool log_writes_ = true;
};

}  // namespace cache
