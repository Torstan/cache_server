#include "cache/hash_slot.h"

#include <array>
#include <limits>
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
  const std::uint64_t min_dl = SlotRoot::MinDeadline(root_ptr_->load(std::memory_order_relaxed));
  if (min_dl != 0 && any_expiring_ != nullptr && !any_expiring_->load(std::memory_order_relaxed)) {
    any_expiring_->store(true, std::memory_order_release);
  }
  min_deadline_us_.store(min_dl, std::memory_order_release);
}

void HashSlot::FinalizeCommitUnlocked(UniqueSlotRoot next_root, std::uint64_t next_seq,
                                      std::uint64_t deadline_us) {
  RecordDeadlineUnlocked(deadline_us);
  slot_seq_ = next_seq;
  PublishRootUnlocked(next_root.release());
}

void HashSlot::CommitRootUnlocked(UniqueSlotRoot next_root, std::uint64_t next_seq,
                                  BinlogRecord record, std::uint64_t now_us,
                                  std::uint64_t deadline_us) {
  if (log_writes_) {
    record.seq = next_seq;
    record.written_at_us = now_us;
    record.deadline_us = deadline_us;
    binlog_buffer_.Append(record);
    retained_log_bytes_.store(binlog_buffer_.RetainedBytes(), std::memory_order_release);
  }
  FinalizeCommitUnlocked(std::move(next_root), next_seq, deadline_us);
}

void HashSlot::CommitRootWithViewsUnlocked(UniqueSlotRoot next_root, std::uint64_t next_seq,
                                           std::span<const std::string_view> log_views,
                                           std::uint64_t now_us, std::uint64_t deadline_us) {
  if (log_writes_) {
    binlog_buffer_.AppendViews(
        BinlogRecordMeta{.seq = next_seq, .written_at_us = now_us, .deadline_us = deadline_us},
        log_views);
    retained_log_bytes_.store(binlog_buffer_.RetainedBytes(), std::memory_order_release);
  }
  FinalizeCommitUnlocked(std::move(next_root), next_seq, deadline_us);
}

void HashSlot::SetPlainString(std::string_view key, std::string_view value, std::uint64_t now_us,
                              std::uint8_t fp) {
  common::MutexLock write_lock(write_mutex_);
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  const std::uint64_t next_seq = slot_seq_ + 1;
  UniqueSlotRoot next_root = SlotRoot::UpsertPlainString(current, next_seq, key, value, 0, fp);

  const std::array<std::string_view, 3> views = {"SET", key, value};
  CommitRootWithViewsUnlocked(std::move(next_root), next_seq, views, now_us, 0);
}

bool HashSlot::Del(std::string_view key, std::uint64_t now_us) {
  common::MutexLock write_lock(write_mutex_);
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  const std::uint64_t next_seq = slot_seq_ + 1;
  UniqueSlotRoot next_root = SlotRoot::EraseLive(current, next_seq, key, now_us);
  if (next_root == nullptr) return false;

  const std::array<std::string_view, 2> views = {"DEL", key};
  CommitRootWithViewsUnlocked(std::move(next_root), next_seq, views, now_us, 0);
  return true;
}

std::size_t HashSlot::DeleteExpired(std::size_t max_keys, std::uint64_t now_us) {
  if (max_keys == 0 || !HasExpiringKeys(now_us)) return 0;

  std::vector<PackedString> expired_keys;
  expired_keys.reserve(max_keys);
  {
    EbrGuard guard(Domain());
    const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
    SlotRoot::CollectExpiredKeys(root, max_keys, now_us, &expired_keys);
  }

  std::size_t deleted = 0;
  for (const PackedString& packed_key : expired_keys) {
    common::MutexLock write_lock(write_mutex_);
    const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
    const std::uint64_t next_seq = slot_seq_ + 1;
    UniqueSlotRoot next_root = SlotRoot::EraseExpired(current, next_seq, packed_key, now_us);
    if (next_root == nullptr) continue;

    const std::array<std::string_view, 2> views = {"DEL", packed_key.View()};
    CommitRootWithViewsUnlocked(std::move(next_root), next_seq, views, now_us, 0);
    ++deleted;
  }
  if (expired_keys.size() < max_keys) {
    common::MutexLock write_lock(write_mutex_);
    RefreshMinDeadlineUnlocked();
  }
  return deleted;
}

bool HashSlot::Expire(std::string_view key, std::int64_t seconds, std::uint64_t now_us) {
  if (seconds <= 0) return Del(key, now_us);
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
      now_us);
}

SlotSnapshot HashSlot::Snapshot() const {
  EbrGuard guard(Domain());
  const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
  if (root == nullptr) return SlotSnapshot{{}, 0};
  return SlotSnapshot{SlotRoot::ToObjectMap(root), root->published_seq};
}

std::uint64_t HashSlot::PublishedSeq() const {
  EbrGuard guard(Domain());
  const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
  return root != nullptr ? root->published_seq : 0;
}

void HashSlot::InstallReplicaSnapshot(ObjectMap map, std::uint64_t seq) {
  common::MutexLock write_lock(write_mutex_);
  UniqueSlotRoot next_root = SlotRoot::FromObjectMap(std::move(map), seq);
  binlog_buffer_.Clear();
  retained_log_bytes_.store(0, std::memory_order_release);
  slot_seq_ = seq;
  PublishRootUnlocked(next_root.release());
  RefreshMinDeadlineUnlocked();
}

void HashSlot::MarkReplicaAppliedSeq(std::uint64_t seq) {
  common::MutexLock write_lock(write_mutex_);
  if (seq <= slot_seq_) return;
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  UniqueSlotRoot next_root = SlotRoot::CloneWithSeq(current, seq);
  slot_seq_ = seq;
  PublishRootUnlocked(next_root.release());
}

std::vector<BinlogRecord> HashSlot::CopyLogsAfter(std::uint64_t seq, std::size_t limit,
                                                  std::size_t max_bytes) const {
  if (retained_log_bytes_.load(std::memory_order_acquire) == 0) return {};
  common::MutexLock write_lock(write_mutex_);
  return binlog_buffer_.CopyAfter(seq, limit, max_bytes);
}

std::pair<std::uint64_t, std::uint64_t> HashSlot::RetainedLogSeqRange() const {
  if (retained_log_bytes_.load(std::memory_order_acquire) == 0) return {0, 0};
  common::MutexLock write_lock(write_mutex_);
  return {binlog_buffer_.MinSeq(), binlog_buffer_.MaxSeq()};
}

std::size_t HashSlot::RetainedLogBytes() const {
  return retained_log_bytes_.load(std::memory_order_acquire);
}

std::size_t HashSlot::AckLogsThroughAndCountBytes(std::uint64_t seq) {
  if (retained_log_bytes_.load(std::memory_order_acquire) == 0) return 0;
  common::MutexLock write_lock(write_mutex_);
  const std::size_t removed = binlog_buffer_.AckThroughAndCountBytes(seq);
  retained_log_bytes_.store(binlog_buffer_.RetainedBytes(), std::memory_order_release);
  return removed;
}

void HashSlot::SetLogWrites(bool enabled) {
  common::MutexLock lock(write_mutex_);
  log_writes_ = enabled;
  if (!enabled) {
    binlog_buffer_.Clear();
    retained_log_bytes_.store(0, std::memory_order_release);
  }
}

void HashSlot::SetReplicaDeadline(std::string_view key, std::uint64_t deadline_us) {
  common::MutexLock lock(write_mutex_);
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  UniqueSlotRoot next_root = SlotRoot::UpdateDeadline(current, key, deadline_us);
  if (next_root == nullptr) return;
  RecordDeadlineUnlocked(deadline_us);
  PublishRootUnlocked(next_root.release());
}

}  // namespace cache
