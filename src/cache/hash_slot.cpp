#include "cache/hash_slot.h"

#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace cache {
namespace {

constexpr std::uint64_t kMicrosPerSecond = 1'000'000ULL;

std::uint64_t SaturatingDeadlineUs(std::uint64_t now_us, std::int64_t seconds) {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  const std::uint64_t sec_u = static_cast<std::uint64_t>(seconds);
  const std::uint64_t ttl_us = sec_u > kMax / kMicrosPerSecond ? kMax : sec_u * kMicrosPerSecond;
  return ttl_us > kMax - now_us ? kMax : now_us + ttl_us;
}

}  // namespace

HashSlot::HashSlot() = default;

HashSlot::~HashSlot() {
  if (root_ptr_ == nullptr) return;
  const SlotRoot* live = root_ptr_->exchange(nullptr, std::memory_order_relaxed);
  DeleteSlotRoot(const_cast<SlotRoot*>(live));
}

void HashSlot::Bind(std::atomic<const SlotRoot*>* external_root, EbrDomain* ebr,
                    std::atomic<bool>* any_expiring) noexcept {
  root_ptr_ = external_root;
  ebr_ = ebr;
  any_expiring_ = any_expiring;
}

ObjectMap HashSlot::SnapshotMap() const {
  EbrGuard guard(Domain());
  const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
  return compact_slot::ToObjectMap(root);
}

void HashSlot::PublishRootUnlocked(const SlotRoot* next_root) {
  const SlotRoot* old_root = root_ptr_->load(std::memory_order_relaxed);
  root_ptr_->store(next_root, std::memory_order_seq_cst);
  if (old_root != nullptr) {
    Domain().Retire(const_cast<SlotRoot*>(old_root), &DeleteSlotRoot);
  }
}

void HashSlot::RecordDeadlineUnlocked(std::uint64_t deadline_us) noexcept {
  if (deadline_us == 0) return;
  if (any_expiring_ != nullptr && !any_expiring_->load(std::memory_order_relaxed)) {
    any_expiring_->store(true, std::memory_order_release);
  }
  const std::uint64_t cur = min_deadline_us_.load(std::memory_order_relaxed);
  if (cur == 0 || deadline_us < cur) {
    min_deadline_us_.store(deadline_us, std::memory_order_release);
  }
}

void HashSlot::RefreshMinDeadlineUnlocked() noexcept {
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  std::uint64_t min_dl = 0;
  if (current != nullptr) {
    if (current->IsCompact()) {
      if (current->HasDeadlines()) {
        const std::uint64_t* dls = compact_slot::Deadlines(current);
        const std::size_t n = compact_slot::Count(current);
        for (std::size_t i = 0; i < n; ++i) {
          const std::uint64_t dl = dls[i];
          if (dl != 0 && (min_dl == 0 || dl < min_dl)) min_dl = dl;
        }
      }
    } else {
      static_cast<const TreeSlotRoot*>(current)->map.ForEach(
          [&](const PackedString&, const RedisObject& obj) {
            const std::uint64_t dl = obj.DeadlineUs();
            if (dl != 0 && (min_dl == 0 || dl < min_dl)) min_dl = dl;
          });
    }
  }
  if (min_dl != 0 && any_expiring_ != nullptr && !any_expiring_->load(std::memory_order_relaxed)) {
    any_expiring_->store(true, std::memory_order_release);
  }
  min_deadline_us_.store(min_dl, std::memory_order_release);
}

std::uint64_t HashSlot::CommitRootUnlocked(UniqueSlotRoot next_root, std::uint64_t next_seq,
                                           BinlogRecord record, std::uint64_t now_us,
                                           std::uint64_t deadline_us) {
  if (log_writes_) {
    record.seq = next_seq;
    record.written_at_us = now_us;
    record.deadline_us = deadline_us;
    binlog_buffer_.Append(std::move(record));
    retained_log_bytes_.store(binlog_buffer_.RetainedBytes(), std::memory_order_release);
  }
  RecordDeadlineUnlocked(deadline_us);
  slot_seq_ = next_seq;
  PublishRootUnlocked(next_root.release());
  return next_seq;
}

std::uint64_t HashSlot::CommitRootWithViewsUnlocked(UniqueSlotRoot next_root,
                                                    std::uint64_t next_seq,
                                                    const std::string_view* log_views,
                                                    std::size_t argc, std::uint64_t now_us,
                                                    std::uint64_t deadline_us) {
  if (log_writes_) {
    binlog_buffer_.AppendViews(next_seq, now_us, deadline_us, log_views, argc);
    retained_log_bytes_.store(binlog_buffer_.RetainedBytes(), std::memory_order_release);
  }
  RecordDeadlineUnlocked(deadline_us);
  slot_seq_ = next_seq;
  PublishRootUnlocked(next_root.release());
  return next_seq;
}

WriteResult HashSlot::SetPlainString(std::string_view key, std::string_view value,
                                     std::uint64_t now_us, std::uint8_t fp) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  const std::uint64_t next_seq = slot_seq_ + 1;
  bool had_existing = false;
  UniqueSlotRoot next_root;

  if (current == nullptr || current->IsCompact()) {
    if (current != nullptr) {
      const std::size_t idx = compact_slot::FindIndex(current, key, fp);
      if (idx != compact_slot::kNotFoundIdx) {
        const std::uint64_t dl =
            current->HasDeadlines() ? compact_slot::Deadlines(current)[idx] : 0;
        had_existing = (dl == 0 || now_us < dl);
      }
    }
    next_root.reset(compact_slot::TryUpsert(current, next_seq, key, value, 0, fp));
    if (next_root == nullptr) {
      ObjectMap promoted =
          compact_slot::ToObjectMap(current).SetAs(key, RedisObject::MakeString(value));
      next_root.reset(new TreeSlotRoot(std::move(promoted), next_seq));
    }
  } else {
    const auto* tree = static_cast<const TreeSlotRoot*>(current);
    const RedisObject* found = tree->map.FindAs(key);
    had_existing = found != nullptr && !found->IsExpired(now_us);
    ObjectMap next_map = tree->map.SetAs(key, RedisObject::MakeString(value));
    next_root.reset(new TreeSlotRoot(std::move(next_map), next_seq));
  }

  const std::string_view views[3] = {"SET", key, value};
  const std::uint64_t seq =
      CommitRootWithViewsUnlocked(std::move(next_root), next_seq, views, 3, now_us, 0);
  return WriteResult{true, !had_existing, seq};
}

void HashSlot::ForEachLiveObject(
    std::uint64_t now_us,
    const std::function<void(const PackedString&, const RedisObject&)>& visitor) const {
  SnapshotMap().ForEach([&](const PackedString& key, const RedisObject& object) {
    if (!object.IsExpired(now_us)) visitor(key, object);
  });
}

WriteResult HashSlot::Del(std::string_view key, std::uint64_t now_us) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  if (current == nullptr) return WriteResult{false, false, slot_seq_};

  const std::uint64_t next_seq = slot_seq_ + 1;
  UniqueSlotRoot next_root;
  if (current->IsCompact()) {
    const std::uint8_t fp = compact_slot::FingerprintForKey(key);
    const std::size_t idx = compact_slot::FindIndex(current, key, fp);
    if (idx == compact_slot::kNotFoundIdx) return WriteResult{false, false, slot_seq_};
    if (current->HasDeadlines()) {
      const std::uint64_t dl = compact_slot::Deadlines(current)[idx];
      if (dl != 0 && now_us >= dl) return WriteResult{false, false, slot_seq_};
    }
    next_root.reset(compact_slot::EraseAt(current, next_seq, idx));
  } else {
    const auto* tree = static_cast<const TreeSlotRoot*>(current);
    const RedisObject* found = tree->map.FindAs(key);
    if (found == nullptr || found->IsExpired(now_us)) return WriteResult{false, false, slot_seq_};
    auto erased = tree->map.EraseAs(key);
    if (!erased) return WriteResult{false, false, slot_seq_};
    next_root.reset(new TreeSlotRoot(std::move(*erased), next_seq));
  }

  const std::string_view views[2] = {"DEL", key};
  const std::uint64_t seq =
      CommitRootWithViewsUnlocked(std::move(next_root), next_seq, views, 2, now_us, 0);
  return WriteResult{true, false, seq};
}

std::size_t HashSlot::DeleteExpired(std::size_t max_keys, std::uint64_t now_us) {
  if (max_keys == 0 || !HasExpiringKeys(now_us)) return 0;

  std::vector<PackedString> expired_keys;
  expired_keys.reserve(max_keys);
  {
    EbrGuard guard(Domain());
    const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
    if (root != nullptr) {
      if (root->IsCompact()) {
        if (root->HasDeadlines()) {
          const std::size_t n = compact_slot::Count(root);
          const std::uint64_t* dls = compact_slot::Deadlines(root);
          for (std::size_t i = 0; i < n && expired_keys.size() < max_keys; ++i) {
            if (dls[i] != 0 && now_us >= dls[i]) {
              expired_keys.emplace_back(compact_slot::EntryAt(root, i).key);
            }
          }
        }
      } else {
        ObjectMap map = static_cast<const TreeSlotRoot*>(root)->map;
        map.ForEachUntil([&](const PackedString& key, const RedisObject& object) {
          if (object.IsExpired(now_us)) {
            expired_keys.push_back(key);
            if (expired_keys.size() >= max_keys) return false;
          }
          return true;
        });
      }
    }
  }

  std::size_t deleted = 0;
  for (const PackedString& packed_key : expired_keys) {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
    if (current == nullptr) continue;
    const std::string_view key_view = packed_key.View();
    const std::uint64_t next_seq = slot_seq_ + 1;
    UniqueSlotRoot next_root;
    if (current->IsCompact()) {
      if (!current->HasDeadlines()) continue;
      const std::size_t idx =
          compact_slot::FindIndex(current, key_view, compact_slot::FingerprintForKey(key_view));
      if (idx == compact_slot::kNotFoundIdx) continue;
      const std::uint64_t dl = compact_slot::Deadlines(current)[idx];
      if (dl == 0 || now_us < dl) continue;
      next_root.reset(compact_slot::EraseAt(current, next_seq, idx));
    } else {
      const auto* tree = static_cast<const TreeSlotRoot*>(current);
      const RedisObject* found = tree->map.Find(packed_key);
      if (found == nullptr || !found->IsExpired(now_us)) continue;
      auto erased = tree->map.Erase(packed_key);
      if (!erased) continue;
      next_root.reset(new TreeSlotRoot(std::move(*erased), next_seq));
    }
    const std::string_view views[2] = {"DEL", key_view};
    CommitRootWithViewsUnlocked(std::move(next_root), next_seq, views, 2, now_us, 0);
    ++deleted;
  }
  if (expired_keys.size() < max_keys) {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    RefreshMinDeadlineUnlocked();
  }
  return deleted;
}

bool HashSlot::Expire(std::string_view key, std::int64_t seconds, std::uint64_t now_us) {
  if (seconds <= 0) return Del(key, now_us).changed;
  const std::uint64_t deadline_us = SaturatingDeadlineUs(now_us, seconds);
  return MutateKey(
             key,
             [deadline_us](const RedisObject* live) -> MutationResult {
               if (live == nullptr) return {false, std::nullopt};
               return {true, live->WithDeadline(deadline_us)};
             },
             [key, seconds]() {
               return BinlogRecord{0, {"EXPIRE", std::string(key), std::to_string(seconds)}, 0, 0};
             },
             now_us)
      .changed;
}

SlotSnapshot HashSlot::Snapshot() const {
  EbrGuard guard(Domain());
  const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
  if (root == nullptr) return SlotSnapshot{{}, 0};
  return SlotSnapshot{compact_slot::ToObjectMap(root), root->published_seq};
}

std::uint64_t HashSlot::PublishedSeq() const {
  EbrGuard guard(Domain());
  const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
  return root != nullptr ? root->published_seq : 0;
}

void HashSlot::InstallReplicaSnapshot(ObjectMap map, std::uint64_t seq) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  UniqueSlotRoot next_root;
  if (!map.Empty() || seq != 0) {
    next_root.reset(compact_slot::TryFromObjectMap(map, seq));
    if (next_root == nullptr) {
      next_root.reset(new TreeSlotRoot(std::move(map), seq));
    }
  }
  binlog_buffer_.Clear();
  retained_log_bytes_.store(0, std::memory_order_release);
  slot_seq_ = seq;
  PublishRootUnlocked(next_root.release());
  RefreshMinDeadlineUnlocked();
}

void HashSlot::MarkReplicaAppliedSeq(std::uint64_t seq) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  if (seq <= slot_seq_) return;
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  UniqueSlotRoot next_root;
  if (current == nullptr) {
    next_root.reset(compact_slot::AllocateEmpty(seq));
  } else if (current->IsCompact()) {
    next_root.reset(compact_slot::CloneWithSeq(current, seq));
  } else {
    ObjectMap map = static_cast<const TreeSlotRoot*>(current)->map;
    next_root.reset(new TreeSlotRoot(std::move(map), seq));
  }
  slot_seq_ = seq;
  PublishRootUnlocked(next_root.release());
}

std::vector<BinlogRecord> HashSlot::CopyLogsAfter(std::uint64_t seq, std::size_t limit,
                                                  std::size_t max_bytes) const {
  if (retained_log_bytes_.load(std::memory_order_acquire) == 0) return {};
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return binlog_buffer_.CopyAfter(seq, limit, max_bytes);
}

std::pair<std::uint64_t, std::uint64_t> HashSlot::RetainedLogSeqRange() const {
  if (retained_log_bytes_.load(std::memory_order_acquire) == 0) return {0, 0};
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return {binlog_buffer_.MinSeq(), binlog_buffer_.MaxSeq()};
}

std::size_t HashSlot::RetainedLogBytes() const {
  return retained_log_bytes_.load(std::memory_order_acquire);
}

std::size_t HashSlot::AckLogsThroughAndCountBytes(std::uint64_t seq) {
  if (retained_log_bytes_.load(std::memory_order_acquire) == 0) return 0;
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  const std::size_t removed = binlog_buffer_.AckThroughAndCountBytes(seq);
  retained_log_bytes_.store(binlog_buffer_.RetainedBytes(), std::memory_order_release);
  return removed;
}

void HashSlot::SetLogWrites(bool enabled) {
  std::lock_guard<std::mutex> lock(write_mutex_);
  log_writes_ = enabled;
  if (!enabled) {
    binlog_buffer_.Clear();
    retained_log_bytes_.store(0, std::memory_order_release);
  }
}

void HashSlot::SetReplicaDeadline(std::string_view key, std::uint64_t deadline_us) {
  std::lock_guard<std::mutex> lock(write_mutex_);
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  if (current == nullptr) return;
  if (current->IsCompact()) {
    const std::uint8_t fp = compact_slot::FingerprintForKey(key);
    const std::size_t idx = compact_slot::FindIndex(current, key, fp);
    if (idx == compact_slot::kNotFoundIdx) return;
    const auto entry = compact_slot::EntryAt(current, idx);
    if (entry.deadline_us == deadline_us) return;
    UniqueSlotRoot next_root(compact_slot::TryUpsert(current, current->published_seq, key,
                                                     entry.value, deadline_us, fp));
    if (next_root == nullptr) {
      RedisObject obj = RedisObject::MakeString(entry.value).WithDeadline(deadline_us);
      ObjectMap promoted = compact_slot::ToObjectMap(current).SetAs(key, std::move(obj));
      next_root.reset(new TreeSlotRoot(std::move(promoted), current->published_seq));
    }
    RecordDeadlineUnlocked(deadline_us);
    PublishRootUnlocked(next_root.release());
    return;
  }
  const auto* tree = static_cast<const TreeSlotRoot*>(current);
  if (const auto* object = tree->map.FindAs(key);
      object != nullptr && object->DeadlineUs() != deadline_us) {
    ObjectMap next_map = tree->map.SetAs(key, object->WithDeadline(deadline_us));
    UniqueSlotRoot next_root(new TreeSlotRoot(std::move(next_map), current->published_seq));
    RecordDeadlineUnlocked(deadline_us);
    PublishRootUnlocked(next_root.release());
  }
}

}  // namespace cache
