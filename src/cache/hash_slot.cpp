#include "cache/hash_slot.h"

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
  const std::uint64_t ttl_us =
      sec_u > kMax / kMicrosPerSecond ? kMax : sec_u * kMicrosPerSecond;
  return ttl_us > kMax - now_us ? kMax : now_us + ttl_us;
}

}  // namespace

ObjectMap HashSlot::SnapshotMap() const {
  std::lock_guard<std::mutex> value_lock(value_mutex_);
  return redis_obj_map_;
}

std::uint64_t HashSlot::CommitUnlocked(ObjectMap next_map, BinlogRecord record,
                                       std::uint64_t now_us,
                                       std::uint64_t deadline_us) {
  const std::uint64_t next_seq = slot_seq_ + 1;
  if (log_writes_) {
    record.seq = next_seq;
    record.written_at_us = now_us;
    record.deadline_us = deadline_us;
    binlog_buffer_.Append(std::move(record));
  }
  slot_seq_ = next_seq;
  {
    std::lock_guard<std::mutex> value_lock(value_mutex_);
    redis_obj_map_ = std::move(next_map);
    published_seq_ = next_seq;
  }
  return next_seq;
}

std::optional<RedisObject> HashSlot::Get(std::string_view key,
                                         std::uint64_t now_us) const {
  const PackedString packed_key(key);
  std::lock_guard<std::mutex> value_lock(value_mutex_);
  const RedisObject* found = redis_obj_map_.Find(packed_key);
  if (found == nullptr || found->IsExpired(now_us)) return std::nullopt;
  return *found;
}

void HashSlot::ForEachLiveObject(
    std::uint64_t now_us,
    const std::function<void(const PackedString&, const RedisObject&)>& visitor)
    const {
  SnapshotMap().ForEach([&](const PackedString& key, const RedisObject& object) {
    if (!object.IsExpired(now_us)) visitor(key, object);
  });
}

WriteResult HashSlot::Set(std::string_view key, RedisObject obj,
                          BinlogRecord record, std::uint64_t now_us) {
  const auto deadline_us = obj.DeadlineUs();
  const PackedString packed_key(key);
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  ObjectMap current_map = SnapshotMap();
  const RedisObject* found = current_map.Find(packed_key);
  const bool created = found == nullptr || found->IsExpired(now_us);
  ObjectMap next_map = current_map.Set(packed_key, std::move(obj));
  const std::uint64_t next_seq =
      CommitUnlocked(std::move(next_map), std::move(record), now_us, deadline_us);
  return WriteResult{Status::kOk, true, created, next_seq};
}

WriteResult HashSlot::Update(
    std::string_view key,
    std::function<std::optional<RedisObject>(std::optional<RedisObject>)> updater,
    BinlogRecord record, std::uint64_t now_us) {
  return Mutate(
      key,
      [&](std::optional<RedisObject> existing) {
        std::optional<RedisObject> next = updater(std::move(existing));
        return MutationResult{next.has_value(), std::move(next)};
      },
      std::move(record), now_us);
}

WriteResult HashSlot::Mutate(
    std::string_view key,
    std::function<MutationResult(std::optional<RedisObject>)> mutator,
    BinlogRecord record, std::uint64_t now_us) {
  const PackedString packed_key(key);
  std::lock_guard<std::mutex> write_lock(write_mutex_);

  ObjectMap current_map = SnapshotMap();
  std::optional<RedisObject> existing;
  if (const RedisObject* found = current_map.Find(packed_key);
      found != nullptr && !found->IsExpired(now_us)) {
    existing = *found;
  }

  const bool had_existing = existing.has_value();
  MutationResult mutation = mutator(std::move(existing));
  if (!mutation.changed) {
    return WriteResult{Status::kOk, false, false, slot_seq_};
  }

  const auto deadline_us = mutation.object ? mutation.object->DeadlineUs() : 0;
  if (mutation.record) record = std::move(*mutation.record);
  ObjectMap next_map;
  if (mutation.object.has_value()) {
    next_map = current_map.Set(packed_key, std::move(*mutation.object));
  } else {
    auto erased = had_existing ? current_map.Erase(packed_key) : std::nullopt;
    if (!erased) return WriteResult{Status::kOk, false, false, slot_seq_};
    next_map = std::move(*erased);
  }

  const std::uint64_t next_seq =
      CommitUnlocked(std::move(next_map), std::move(record), now_us, deadline_us);
  return WriteResult{Status::kOk, true, !had_existing && mutation.object.has_value(),
                     next_seq};
}

WriteResult HashSlot::Del(std::string_view key, std::uint64_t now_us) {
  const PackedString packed_key(key);
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  ObjectMap current_map = SnapshotMap();
  const RedisObject* found = current_map.Find(packed_key);
  if (found == nullptr || found->IsExpired(now_us)) {
    return WriteResult{Status::kOk, false, false, slot_seq_};
  }
  auto erased = current_map.Erase(packed_key);
  if (!erased) return WriteResult{Status::kOk, false, false, slot_seq_};
  BinlogRecord record;
  record.args = {"DEL", std::string(key)};
  const std::uint64_t next_seq =
      CommitUnlocked(std::move(*erased), std::move(record), now_us, 0);
  return WriteResult{Status::kOk, true, false, next_seq};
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
    ObjectMap current_map = SnapshotMap();
    const RedisObject* found = current_map.Find(packed_key);
    if (found == nullptr || !found->IsExpired(now_us)) continue;
    auto erased = current_map.Erase(packed_key);
    if (!erased) continue;
    BinlogRecord record;
    record.args = {"DEL", packed_key.ToString()};
    CommitUnlocked(std::move(*erased), std::move(record), now_us, 0);
    ++deleted;
  }
  return deleted;
}

bool HashSlot::Expire(std::string_view key, std::int64_t seconds,
                      std::uint64_t now_us) {
  if (seconds <= 0) return Del(key, now_us).changed;

  const PackedString packed_key(key);
  const std::uint64_t deadline_us = SaturatingDeadlineUs(now_us, seconds);
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  ObjectMap current_map = SnapshotMap();
  const RedisObject* found = current_map.Find(packed_key);
  if (found == nullptr || found->IsExpired(now_us)) return false;
  ObjectMap next_map = current_map.Set(packed_key, found->WithDeadline(deadline_us));
  BinlogRecord record;
  record.args = {"EXPIRE", std::string(key), std::to_string(seconds)};
  CommitUnlocked(std::move(next_map), std::move(record), now_us, deadline_us);
  return true;
}

std::int64_t HashSlot::Ttl(std::string_view key, std::uint64_t now_us) const {
  const auto object = Get(key, now_us);
  if (!object) return -2;
  if (object->DeadlineUs() == 0) return -1;
  return static_cast<std::int64_t>((object->DeadlineUs() - now_us) / kMicrosPerSecond);
}

SlotSnapshot HashSlot::Snapshot() const {
  std::lock_guard<std::mutex> value_lock(value_mutex_);
  return SlotSnapshot{redis_obj_map_, published_seq_};
}

void HashSlot::InstallReplicaSnapshot(ObjectMap map, std::uint64_t seq) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  binlog_buffer_.Clear();
  slot_seq_ = seq;
  std::lock_guard<std::mutex> value_lock(value_mutex_);
  redis_obj_map_ = std::move(map);
  published_seq_ = seq;
}

void HashSlot::MarkReplicaAppliedSeq(std::uint64_t seq) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  if (seq <= slot_seq_) return;
  slot_seq_ = seq;
  std::lock_guard<std::mutex> value_lock(value_mutex_);
  if (seq > published_seq_) published_seq_ = seq;
}

std::vector<BinlogRecord> HashSlot::CopyLogsAfter(std::uint64_t seq,
                                                  std::size_t limit,
                                                  std::size_t max_bytes) const {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return binlog_buffer_.CopyAfter(seq, limit, max_bytes);
}

std::pair<std::uint64_t, std::uint64_t> HashSlot::RetainedLogSeqRange() const {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return {binlog_buffer_.MinSeq(), binlog_buffer_.MaxSeq()};
}

std::uint64_t HashSlot::MinRetainedLogSeq() const {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return binlog_buffer_.MinSeq();
}

std::uint64_t HashSlot::MaxRetainedLogSeq() const {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return binlog_buffer_.MaxSeq();
}

std::size_t HashSlot::RetainedLogBytes() const {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return binlog_buffer_.RetainedBytes();
}

std::size_t HashSlot::AckLogsThroughAndCountBytes(std::uint64_t seq) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  return binlog_buffer_.AckThroughAndCountBytes(seq);
}

void HashSlot::AckLogsThrough(std::uint64_t seq) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  binlog_buffer_.AckThrough(seq);
}

void HashSlot::SetLogWrites(bool enabled) {
  std::lock_guard<std::mutex> lock(write_mutex_);
  log_writes_ = enabled;
  if (!enabled) binlog_buffer_.Clear();
}

void HashSlot::SetReplicaDeadline(std::string_view key, std::uint64_t deadline_us) {
  const PackedString packed(key);
  std::lock_guard<std::mutex> lock(write_mutex_);
  ObjectMap current_map = SnapshotMap();
  if (const auto* object = current_map.Find(packed)) {
    ObjectMap next_map = current_map.Set(packed, object->WithDeadline(deadline_us));
    std::lock_guard<std::mutex> value_lock(value_mutex_);
    redis_obj_map_ = std::move(next_map);
  }
}

}  // namespace cache
