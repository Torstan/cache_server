#pragma once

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
#include "cache/redis_object.h"

namespace cache {

struct SlotSnapshot {
  ObjectMap map;
  std::uint64_t published_seq = 0;
};

class HashSlot {
 public:
  std::optional<RedisObject> Get(std::string_view key, std::uint64_t now_us) const;
  // Visitor references are valid only for the duration of each callback.
  void ForEachLiveObject(
      std::uint64_t now_us,
      const std::function<void(const PackedString&, const RedisObject&)>& visitor) const;
  WriteResult Set(std::string_view key, RedisObject obj, BinlogRecord record,
                  std::uint64_t now_us);
  WriteResult Update(
      std::string_view key,
      std::function<std::optional<RedisObject>(std::optional<RedisObject>)> updater,
      BinlogRecord record, std::uint64_t now_us);
  WriteResult Mutate(
      std::string_view key,
      std::function<MutationResult(std::optional<RedisObject>)> mutator,
      BinlogRecord record, std::uint64_t now_us);

  template <typename Mutator, typename RecordBuilder>
  WriteResult MutateKey(std::string_view key, Mutator&& mutator,
                        RecordBuilder&& build_record, std::uint64_t now_us) {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    ObjectMap current_map = SnapshotMap();
    const RedisObject* found = current_map.FindAs(key);
    const RedisObject* live =
        (found != nullptr && !found->IsExpired(now_us)) ? found : nullptr;
    const bool had_existing = live != nullptr;

    MutationResult mutation = mutator(live);
    if (!mutation.changed) {
      return WriteResult{Status::kOk, false, false, slot_seq_};
    }

    const auto deadline_us = mutation.object ? mutation.object->DeadlineUs() : 0;
    ObjectMap next_map;
    if (mutation.object.has_value()) {
      next_map = current_map.SetAs(key, std::move(*mutation.object));
    } else {
      auto erased = had_existing ? current_map.EraseAs(key) : std::nullopt;
      if (!erased) return WriteResult{Status::kOk, false, false, slot_seq_};
      next_map = std::move(*erased);
    }

    BinlogRecord record;
    if (log_writes_) {
      record = mutation.record ? std::move(*mutation.record) : build_record();
    }
    const std::uint64_t next_seq =
        CommitUnlocked(std::move(next_map), std::move(record), now_us, deadline_us);
    return WriteResult{Status::kOk, true, !had_existing && mutation.object.has_value(),
                       next_seq};
  }

  WriteResult Del(std::string_view key, std::uint64_t now_us);
  std::size_t DeleteExpired(std::size_t max_keys, std::uint64_t now_us);
  bool Expire(std::string_view key, std::int64_t seconds, std::uint64_t now_us);
  std::int64_t Ttl(std::string_view key, std::uint64_t now_us) const;
  SlotSnapshot Snapshot() const;
  void InstallReplicaSnapshot(ObjectMap map, std::uint64_t seq);
  void MarkReplicaAppliedSeq(std::uint64_t seq);
  void SetLogWrites(bool enabled);
  void SetReplicaDeadline(std::string_view key, std::uint64_t deadline_us);
  std::vector<BinlogRecord> CopyLogsAfter(
      std::uint64_t seq, std::size_t limit,
      std::size_t max_bytes = std::numeric_limits<std::size_t>::max()) const;
  std::pair<std::uint64_t, std::uint64_t> RetainedLogSeqRange() const;
  std::uint64_t MinRetainedLogSeq() const;
  std::uint64_t MaxRetainedLogSeq() const;
  std::size_t RetainedLogBytes() const;
  std::size_t AckLogsThroughAndCountBytes(std::uint64_t seq);
  void AckLogsThrough(std::uint64_t seq);

 private:
  ObjectMap SnapshotMap() const;
  std::uint64_t CommitUnlocked(ObjectMap next_map, BinlogRecord record,
                               std::uint64_t now_us, std::uint64_t deadline_us);

  mutable std::mutex write_mutex_;
  mutable std::mutex value_mutex_;
  ObjectMap redis_obj_map_;
  BinlogBuffer binlog_buffer_;
  std::uint64_t slot_seq_ = 0;
  std::uint64_t published_seq_ = 0;
  bool log_writes_ = true;
};

}  // namespace cache
