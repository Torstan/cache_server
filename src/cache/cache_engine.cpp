#include "cache/cache_engine.h"

#include <array>
#include <limits>
#include <utility>
#include <vector>

#include "common/parse_utils.h"

namespace cache {
namespace {

constexpr std::uint64_t kMicrosPerSecond = 1'000'000ULL;

std::uint64_t SaturatingDeadlineUs(std::uint64_t now_us, std::int64_t seconds) noexcept {
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  const std::uint64_t sec_u = static_cast<std::uint64_t>(seconds);
  const std::uint64_t ttl_us = sec_u > kMax / kMicrosPerSecond ? kMax : sec_u * kMicrosPerSecond;
  return ttl_us > kMax - now_us ? kMax : now_us + ttl_us;
}

}  // namespace

CacheEngine::CacheEngine()
    : hot_roots_(std::make_unique<std::atomic<const SlotRoot*>[]>(common::kSlotCount)),
      slots_(std::make_unique<ColdSlot[]>(common::kSlotCount)) {
  for (std::size_t i = 0; i < common::kSlotCount; ++i) {
    hot_roots_[i].store(nullptr, std::memory_order_relaxed);
  }
}

CacheEngine::~CacheEngine() {
  if (!hot_roots_) return;
  for (std::size_t i = 0; i < common::kSlotCount; ++i) {
    const SlotRoot* live = hot_roots_[i].exchange(nullptr, std::memory_order_relaxed);
    DeleteSlotRoot(const_cast<SlotRoot*>(live));
  }
}

void CacheEngine::PublishRootUnlocked(std::atomic<const SlotRoot*>& hot_root,
                                      const SlotRoot* next_root) {
  const SlotRoot* old_root = hot_root.load(std::memory_order_relaxed);
  hot_root.store(next_root, std::memory_order_seq_cst);
  if (old_root != nullptr) {
    ebr_.Retire(const_cast<SlotRoot*>(old_root), &DeleteSlotRoot);
  }
}

void CacheEngine::RecordDeadlineUnlocked(ColdSlot& slot, std::uint64_t deadline_us) noexcept {
  if (deadline_us == 0) return;
  if (!any_expiring_keys_.load(std::memory_order_relaxed)) {
    any_expiring_keys_.store(true, std::memory_order_release);
  }
  const std::uint64_t cur = slot.min_deadline_us.load(std::memory_order_relaxed);
  if (cur == 0 || deadline_us < cur) {
    slot.min_deadline_us.store(deadline_us, std::memory_order_release);
  }
}

void CacheEngine::RefreshMinDeadlineUnlocked(
    ColdSlot& slot, const std::atomic<const SlotRoot*>& hot_root) noexcept {
  const std::uint64_t min_dl = SlotRoot::MinDeadline(hot_root.load(std::memory_order_relaxed));
  if (min_dl != 0 && !any_expiring_keys_.load(std::memory_order_relaxed)) {
    any_expiring_keys_.store(true, std::memory_order_release);
  }
  slot.min_deadline_us.store(min_dl, std::memory_order_release);
}

void CacheEngine::FinalizeCommitUnlocked(ColdSlot& slot, std::atomic<const SlotRoot*>& hot_root,
                                         UniqueSlotRoot next_root, std::uint64_t next_seq,
                                         std::uint64_t deadline_us) {
  RecordDeadlineUnlocked(slot, deadline_us);
  slot.slot_seq = next_seq;
  PublishRootUnlocked(hot_root, next_root.release());
}

void CacheEngine::CommitRootWithViewsUnlocked(ColdSlot& slot,
                                              std::atomic<const SlotRoot*>& hot_root,
                                              UniqueSlotRoot next_root, std::uint64_t next_seq,
                                              std::span<const std::string_view> log_views,
                                              std::uint64_t now_us, std::uint64_t deadline_us) {
  if (slot.log_writes) {
    slot.binlog_buffer.AppendViews(
        BinlogRecordMeta{.seq = next_seq, .written_at_us = now_us, .deadline_us = deadline_us},
        log_views);
    slot.retained_log_bytes.store(slot.binlog_buffer.RetainedBytes(), std::memory_order_release);
  }
  FinalizeCommitUnlocked(slot, hot_root, std::move(next_root), next_seq, deadline_us);
}

void CacheEngine::SetPlainString(std::string_view key, std::string_view value,
                                 std::uint64_t now_us) {
  const std::uint64_t h = common::Fnva64(key);
  const std::size_t slot_id = static_cast<std::size_t>(h % common::kSlotCount);
  ColdSlot& slot = slots_[slot_id];
  std::atomic<const SlotRoot*>& hot_root = hot_roots_[slot_id];
  common::MutexLock write_lock(slot.write_mutex);
  const SlotRoot* current = hot_root.load(std::memory_order_relaxed);
  const std::uint64_t next_seq = slot.slot_seq + 1;
  UniqueSlotRoot next_root =
      SlotRoot::UpsertPlainString(current, next_seq, key, value, 0, SlotRoot::Fingerprint(h));

  const std::array<std::string_view, 3> views = {"SET", key, value};
  CommitRootWithViewsUnlocked(slot, hot_root, std::move(next_root), next_seq, views, now_us, 0);
}

bool CacheEngine::Del(std::string_view key, std::uint64_t now_us) {
  const std::size_t slot_id = common::SlotForKey(key);
  ColdSlot& slot = slots_[slot_id];
  std::atomic<const SlotRoot*>& hot_root = hot_roots_[slot_id];
  common::MutexLock write_lock(slot.write_mutex);
  const SlotRoot* current = hot_root.load(std::memory_order_relaxed);
  const std::uint64_t next_seq = slot.slot_seq + 1;
  UniqueSlotRoot next_root = SlotRoot::EraseLive(current, next_seq, key, now_us);
  if (next_root == nullptr) return false;

  const std::array<std::string_view, 2> views = {"DEL", key};
  CommitRootWithViewsUnlocked(slot, hot_root, std::move(next_root), next_seq, views, now_us, 0);
  return true;
}

bool CacheEngine::Expire(std::string_view key, std::int64_t seconds, std::uint64_t now_us) {
  if (seconds <= 0) return Del(key, now_us);
  const std::uint64_t deadline_us = SaturatingDeadlineUs(now_us, seconds);
  return MutateKey(
      key,
      [deadline_us](const RedisObject* live) -> MutationResult {
        if (live == nullptr) return {false, std::nullopt};
        return {true, live->WithDeadline(deadline_us)};
      },
      [key, seconds](auto&& emit) {
        std::array<char, 32> buf;
        const std::array<std::string_view, 3> views = {"EXPIRE", key,
                                                       common::FormatInt64ToBuffer(seconds, buf)};
        emit(views);
      },
      now_us);
}

std::size_t CacheEngine::DeleteExpiredInSlot(std::size_t slot_id, std::size_t max_keys,
                                             std::uint64_t now_us) {
  CheckSlotId(slot_id);
  ColdSlot& slot = slots_[slot_id];
  if (max_keys == 0 || !SlotHasExpiringKeys(slot, now_us)) return 0;

  std::atomic<const SlotRoot*>& hot_root = hot_roots_[slot_id];
  std::vector<PackedString> expired_keys;
  expired_keys.reserve(max_keys);
  {
    EbrGuard guard(ebr_);
    const SlotRoot* root = hot_root.load(std::memory_order_acquire);
    SlotRoot::CollectExpiredKeys(root, max_keys, now_us, &expired_keys);
  }

  std::size_t deleted = 0;
  for (const PackedString& packed_key : expired_keys) {
    common::MutexLock write_lock(slot.write_mutex);
    const SlotRoot* current = hot_root.load(std::memory_order_relaxed);
    const std::uint64_t next_seq = slot.slot_seq + 1;
    UniqueSlotRoot next_root = SlotRoot::EraseExpired(current, next_seq, packed_key, now_us);
    if (next_root == nullptr) continue;

    const std::array<std::string_view, 2> views = {"DEL", packed_key.View()};
    CommitRootWithViewsUnlocked(slot, hot_root, std::move(next_root), next_seq, views, now_us, 0);
    ++deleted;
  }
  if (expired_keys.size() < max_keys) {
    common::MutexLock write_lock(slot.write_mutex);
    RefreshMinDeadlineUnlocked(slot, hot_root);
  }
  return deleted;
}

std::size_t CacheEngine::SweepExpiredSlots(std::size_t max_slots, std::uint64_t now_us) {
  constexpr std::size_t kMaxExpiredKeysPerSlot = 64;
  if (max_slots == 0 || !HasAnyExpiringKeys()) return 0;

  const std::size_t start = expire_sweep_cursor_.fetch_add(max_slots, std::memory_order_relaxed);
  std::size_t deleted = 0;
  for (std::size_t i = 0; i < max_slots; ++i) {
    const std::size_t slot_id = (start + i) % common::kSlotCount;
    deleted += DeleteExpiredInSlot(slot_id, kMaxExpiredKeysPerSlot, now_us);
  }
  return deleted;
}

SlotSnapshot CacheEngine::SnapshotSlot(std::size_t slot_id) const {
  CheckSlotId(slot_id);
  EbrGuard guard(ebr_);
  const SlotRoot* root = hot_roots_[slot_id].load(std::memory_order_acquire);
  if (root == nullptr) return SlotSnapshot{{}, 0};
  return SlotSnapshot{SlotRoot::ToObjectMap(root), root->published_seq};
}

std::uint64_t CacheEngine::SlotPublishedSeq(std::size_t slot_id) const {
  CheckSlotId(slot_id);
  EbrGuard guard(ebr_);
  const SlotRoot* root = hot_roots_[slot_id].load(std::memory_order_acquire);
  return root != nullptr ? root->published_seq : 0;
}

SlotBacklog CacheEngine::ReadSlotBacklog(std::size_t slot_id, std::uint64_t after_seq,
                                         std::size_t limit, std::size_t max_bytes) const {
  const std::uint64_t observed = SlotPublishedSeq(slot_id);
  if (after_seq == observed) {
    return {.published_seq = observed, .need_snapshot = false, .records = {}};
  }
  const ColdSlot& slot = slots_[slot_id];
  if (slot.retained_log_bytes.load(std::memory_order_acquire) == 0) {
    return {.published_seq = observed, .need_snapshot = true, .records = {}};
  }

  common::MutexLock write_lock(slot.write_mutex);
  // Roots are replaced (and retired) only under write_mutex, so the current root
  // stays alive while it is held.
  const SlotRoot* root = hot_roots_[slot_id].load(std::memory_order_relaxed);
  SlotBacklog backlog{.published_seq = root != nullptr ? root->published_seq : 0,
                      .need_snapshot = false,
                      .records = {}};
  if (after_seq == backlog.published_seq) return backlog;
  const BinlogBuffer& buffer = slot.binlog_buffer;
  const bool resumable = after_seq < backlog.published_seq && !buffer.Empty() &&
                         after_seq + 1 >= buffer.MinSeq() && after_seq <= buffer.MaxSeq();
  if (!resumable) {
    backlog.need_snapshot = true;
    return backlog;
  }
  backlog.records = buffer.CopyAfter(after_seq, limit, max_bytes);
  return backlog;
}

std::vector<BinlogRecord> CacheEngine::CopySlotLogsAfter(std::size_t slot_id, std::uint64_t seq,
                                                         std::size_t limit,
                                                         std::size_t max_bytes) const {
  CheckSlotId(slot_id);
  const ColdSlot& slot = slots_[slot_id];
  if (slot.retained_log_bytes.load(std::memory_order_acquire) == 0) return {};
  common::MutexLock write_lock(slot.write_mutex);
  return slot.binlog_buffer.CopyAfter(seq, limit, max_bytes);
}

std::pair<std::uint64_t, std::uint64_t> CacheEngine::SlotRetainedLogSeqRange(
    std::size_t slot_id) const {
  CheckSlotId(slot_id);
  const ColdSlot& slot = slots_[slot_id];
  if (slot.retained_log_bytes.load(std::memory_order_acquire) == 0) return {0, 0};
  common::MutexLock write_lock(slot.write_mutex);
  return {slot.binlog_buffer.MinSeq(), slot.binlog_buffer.MaxSeq()};
}

std::size_t CacheEngine::SlotRetainedLogBytes(std::size_t slot_id) const {
  CheckSlotId(slot_id);
  return slots_[slot_id].retained_log_bytes.load(std::memory_order_acquire);
}

std::size_t CacheEngine::AckSlotLogsThroughAndCountBytes(std::size_t slot_id, std::uint64_t seq) {
  CheckSlotId(slot_id);
  ColdSlot& slot = slots_[slot_id];
  if (slot.retained_log_bytes.load(std::memory_order_acquire) == 0) return 0;
  common::MutexLock write_lock(slot.write_mutex);
  const std::size_t removed = slot.binlog_buffer.AckThroughAndCountBytes(seq);
  slot.retained_log_bytes.store(slot.binlog_buffer.RetainedBytes(), std::memory_order_release);
  return removed;
}

void CacheEngine::InstallSlotReplicaSnapshot(std::size_t slot_id, ObjectMap map,
                                             std::uint64_t seq) {
  CheckSlotId(slot_id);
  ColdSlot& slot = slots_[slot_id];
  std::atomic<const SlotRoot*>& hot_root = hot_roots_[slot_id];
  common::MutexLock write_lock(slot.write_mutex);
  UniqueSlotRoot next_root = SlotRoot::FromObjectMap(std::move(map), seq);
  slot.binlog_buffer.Clear();
  slot.retained_log_bytes.store(0, std::memory_order_release);
  slot.slot_seq = seq;
  PublishRootUnlocked(hot_root, next_root.release());
  RefreshMinDeadlineUnlocked(slot, hot_root);
}

void CacheEngine::MarkSlotReplicaAppliedSeq(std::size_t slot_id, std::uint64_t seq) {
  CheckSlotId(slot_id);
  ColdSlot& slot = slots_[slot_id];
  std::atomic<const SlotRoot*>& hot_root = hot_roots_[slot_id];
  common::MutexLock write_lock(slot.write_mutex);
  if (seq <= slot.slot_seq) return;
  const SlotRoot* current = hot_root.load(std::memory_order_relaxed);
  UniqueSlotRoot next_root = SlotRoot::CloneWithSeq(current, seq);
  slot.slot_seq = seq;
  PublishRootUnlocked(hot_root, next_root.release());
}

void CacheEngine::SetSlotReplicaDeadline(std::size_t slot_id, std::string_view key,
                                         std::uint64_t deadline_us) {
  CheckSlotId(slot_id);
  ColdSlot& slot = slots_[slot_id];
  std::atomic<const SlotRoot*>& hot_root = hot_roots_[slot_id];
  common::MutexLock write_lock(slot.write_mutex);
  const SlotRoot* current = hot_root.load(std::memory_order_relaxed);
  UniqueSlotRoot next_root = SlotRoot::UpdateDeadline(current, key, deadline_us);
  if (next_root == nullptr) return;
  RecordDeadlineUnlocked(slot, deadline_us);
  PublishRootUnlocked(hot_root, next_root.release());
}

void CacheEngine::SetBinlogEnabled(bool enabled) {
  for (std::size_t i = 0; i < common::kSlotCount; ++i) {
    ColdSlot& slot = slots_[i];
    common::MutexLock write_lock(slot.write_mutex);
    slot.log_writes = enabled;
    if (!enabled) {
      slot.binlog_buffer.Clear();
      slot.retained_log_bytes.store(0, std::memory_order_release);
    }
  }
}

}  // namespace cache
