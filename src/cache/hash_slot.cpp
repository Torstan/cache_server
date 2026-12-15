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
  const SlotRoot* live = root_ptr_->exchange(nullptr, std::memory_order_relaxed);
  delete live;
}

void HashSlot::Bind(std::atomic<const SlotRoot*>* external_root, EbrDomain* ebr) noexcept {
  root_ptr_ = external_root;
  ebr_ = ebr;
}

ObjectMap HashSlot::SnapshotMap() const {
  EbrGuard guard(Domain());
  const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
  return root != nullptr ? root->map : ObjectMap{};
}

void HashSlot::PublishRootUnlocked(const SlotRoot* next_root) {
  const SlotRoot* old_root = root_ptr_->load(std::memory_order_relaxed);
  root_ptr_->store(next_root, std::memory_order_seq_cst);
  if (old_root != nullptr) {
    Domain().Retire(const_cast<SlotRoot*>(old_root), &DeleteSlotRoot);
  }
}

std::uint64_t HashSlot::CommitUnlocked(ObjectMap next_map, BinlogRecord record,
                                       std::uint64_t now_us, std::uint64_t deadline_us) {
  const std::uint64_t next_seq = slot_seq_ + 1;
  auto next_root = std::make_unique<SlotRoot>(SlotRoot{std::move(next_map), next_seq});
  if (log_writes_) {
    record.seq = next_seq;
    record.written_at_us = now_us;
    record.deadline_us = deadline_us;
    binlog_buffer_.Append(std::move(record));
  }
  slot_seq_ = next_seq;
  PublishRootUnlocked(next_root.release());
  return next_seq;
}

std::optional<RedisObject> HashSlot::Get(std::string_view key, std::uint64_t now_us) const {
  EbrGuard guard(Domain());
  const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
  if (root == nullptr) return std::nullopt;
  const RedisObject* found = root->map.FindAs(key);
  if (found == nullptr || found->IsExpired(now_us)) return std::nullopt;
  return *found;
}

WriteResult HashSlot::SetPlainString(std::string_view key, std::string_view value,
                                     std::uint64_t now_us) {
  return MutateKey(
      key,
      [value](const RedisObject*) -> MutationResult {
        return {true, RedisObject::MakeString(value)};
      },
      [key, value]() {
        return BinlogRecord{0, {"SET", std::string(key), std::string(value)}, 0, 0};
      },
      now_us);
}

void HashSlot::ForEachLiveObject(
    std::uint64_t now_us,
    const std::function<void(const PackedString&, const RedisObject&)>& visitor) const {
  SnapshotMap().ForEach([&](const PackedString& key, const RedisObject& object) {
    if (!object.IsExpired(now_us)) visitor(key, object);
  });
}

WriteResult HashSlot::Del(std::string_view key, std::uint64_t now_us) {
  return MutateKey(
      key,
      [](const RedisObject* live) -> MutationResult { return {live != nullptr, std::nullopt}; },
      [key]() { return BinlogRecord{0, {"DEL", std::string(key)}, 0, 0}; }, now_us);
}

std::size_t HashSlot::DeleteExpired(std::size_t max_keys, std::uint64_t now_us) {
  if (max_keys == 0) return 0;

  std::vector<PackedString> expired_keys;
  expired_keys.reserve(max_keys);
  SnapshotMap().ForEachUntil([&](const PackedString& key, const RedisObject& object) {
    if (object.IsExpired(now_us)) {
      expired_keys.push_back(key);
      if (expired_keys.size() >= max_keys) return false;
    }
    return true;
  });

  std::size_t deleted = 0;
  for (const PackedString& packed_key : expired_keys) {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
    if (current == nullptr) continue;
    const RedisObject* found = current->map.Find(packed_key);
    if (found == nullptr || !found->IsExpired(now_us)) continue;
    auto erased = current->map.Erase(packed_key);
    if (!erased) continue;
    BinlogRecord record;
    if (log_writes_) record.args = {"DEL", packed_key.ToString()};
    CommitUnlocked(std::move(*erased), std::move(record), now_us, 0);
    ++deleted;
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

std::int64_t HashSlot::Ttl(std::string_view key, std::uint64_t now_us) const {
  const auto object = Get(key, now_us);
  if (!object) return -2;
  if (object->DeadlineUs() == 0) return -1;
  return static_cast<std::int64_t>((object->DeadlineUs() - now_us) / kMicrosPerSecond);
}

SlotSnapshot HashSlot::Snapshot() const {
  EbrGuard guard(Domain());
  const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
  if (root == nullptr) return SlotSnapshot{{}, 0};
  return SlotSnapshot{root->map, root->published_seq};
}

std::uint64_t HashSlot::PublishedSeq() const {
  EbrGuard guard(Domain());
  const SlotRoot* root = root_ptr_->load(std::memory_order_acquire);
  return root != nullptr ? root->published_seq : 0;
}

void HashSlot::InstallReplicaSnapshot(ObjectMap map, std::uint64_t seq) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  std::unique_ptr<SlotRoot> next_root;
  if (!map.Empty() || seq != 0) {
    next_root = std::make_unique<SlotRoot>(SlotRoot{std::move(map), seq});
  }
  binlog_buffer_.Clear();
  slot_seq_ = seq;
  PublishRootUnlocked(next_root.release());
}

void HashSlot::MarkReplicaAppliedSeq(std::uint64_t seq) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  if (seq <= slot_seq_) return;
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  ObjectMap map = current != nullptr ? current->map : ObjectMap{};
  auto next_root = std::make_unique<SlotRoot>(SlotRoot{std::move(map), seq});
  slot_seq_ = seq;
  PublishRootUnlocked(next_root.release());
}

std::vector<BinlogRecord> HashSlot::CopyLogsAfter(std::uint64_t seq, std::size_t limit,
                                                  std::size_t max_bytes) const {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return binlog_buffer_.CopyAfter(seq, limit, max_bytes);
}

std::pair<std::uint64_t, std::uint64_t> HashSlot::RetainedLogSeqRange() const {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return {binlog_buffer_.MinSeq(), binlog_buffer_.MaxSeq()};
}

std::size_t HashSlot::RetainedLogBytes() const {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return binlog_buffer_.RetainedBytes();
}

std::size_t HashSlot::AckLogsThroughAndCountBytes(std::uint64_t seq) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return binlog_buffer_.AckThroughAndCountBytes(seq);
}

void HashSlot::SetLogWrites(bool enabled) {
  std::lock_guard<std::mutex> lock(write_mutex_);
  log_writes_ = enabled;
  if (!enabled) binlog_buffer_.Clear();
}

void HashSlot::SetReplicaDeadline(std::string_view key, std::uint64_t deadline_us) {
  std::lock_guard<std::mutex> lock(write_mutex_);
  const SlotRoot* current = root_ptr_->load(std::memory_order_relaxed);
  if (current == nullptr) return;
  if (const auto* object = current->map.FindAs(key);
      object != nullptr && object->DeadlineUs() != deadline_us) {
    ObjectMap next_map = current->map.SetAs(key, object->WithDeadline(deadline_us));
    auto next_root =
        std::make_unique<SlotRoot>(SlotRoot{std::move(next_map), current->published_seq});
    PublishRootUnlocked(next_root.release());
  }
}

}  // namespace cache
