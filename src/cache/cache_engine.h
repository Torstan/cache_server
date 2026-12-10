#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "cache/hash_slot.h"
#include "common/hash.h"

namespace cache {

class CacheEngine {
 public:
  CacheEngine() : slots_(std::make_unique<HashSlot[]>(common::kSlotCount)) {}

  std::optional<RedisObject> Get(std::string_view key, std::uint64_t now_us) const {
    return SlotForKey(key).Get(key, now_us);
  }
  void ForEachLiveObjectInSlot(
      std::size_t slot_id, std::uint64_t now_us,
      const std::function<void(const PackedString&, const RedisObject&)>& visitor) const {
    SlotById(slot_id).ForEachLiveObject(now_us, visitor);
  }
  WriteResult Set(std::string_view key, RedisObject obj, BinlogRecord record,
                  std::uint64_t now_us) {
    return SlotForKey(key).Set(key, std::move(obj), std::move(record), now_us);
  }
  WriteResult Update(
      std::string_view key,
      std::function<std::optional<RedisObject>(std::optional<RedisObject>)> updater,
      BinlogRecord record, std::uint64_t now_us) {
    return SlotForKey(key).Update(key, std::move(updater), std::move(record), now_us);
  }
  WriteResult Mutate(
      std::string_view key,
      std::function<MutationResult(std::optional<RedisObject>)> mutator,
      BinlogRecord record, std::uint64_t now_us) {
    return SlotForKey(key).Mutate(key, std::move(mutator), std::move(record), now_us);
  }
  template <typename Mutator, typename RecordBuilder>
  WriteResult MutateKey(std::string_view key, Mutator&& mutator,
                        RecordBuilder&& build_record, std::uint64_t now_us) {
    return SlotForKey(key).MutateKey(key, std::forward<Mutator>(mutator),
                                     std::forward<RecordBuilder>(build_record), now_us);
  }
  WriteResult Del(std::string_view key, std::uint64_t now_us) {
    return SlotForKey(key).Del(key, now_us);
  }
  std::size_t DeleteExpiredInSlot(std::size_t slot_id, std::size_t max_keys,
                                  std::uint64_t now_us) {
    return SlotById(slot_id).DeleteExpired(max_keys, now_us);
  }
  bool Expire(std::string_view key, std::int64_t seconds, std::uint64_t now_us) {
    return SlotForKey(key).Expire(key, seconds, now_us);
  }
  std::int64_t Ttl(std::string_view key, std::uint64_t now_us) const {
    return SlotForKey(key).Ttl(key, now_us);
  }
  void InstallSlotReplicaSnapshot(std::size_t slot_id, ObjectMap map, std::uint64_t seq) {
    SlotById(slot_id).InstallReplicaSnapshot(std::move(map), seq);
  }
  void MarkSlotReplicaAppliedSeq(std::size_t slot_id, std::uint64_t seq) {
    SlotById(slot_id).MarkReplicaAppliedSeq(seq);
  }
  void DisableBinlog() {
    for (std::size_t i = 0; i < common::kSlotCount; ++i) slots_[i].SetLogWrites(false);
  }

  HashSlot& SlotForKey(std::string_view key) { return slots_[common::SlotForKey(key)]; }
  const HashSlot& SlotForKey(std::string_view key) const {
    return slots_[common::SlotForKey(key)];
  }
  HashSlot& SlotById(std::size_t slot_id) {
    if (slot_id >= common::kSlotCount) throw std::out_of_range("slot_id out of range");
    return slots_[slot_id];
  }
  const HashSlot& SlotById(std::size_t slot_id) const {
    if (slot_id >= common::kSlotCount) throw std::out_of_range("slot_id out of range");
    return slots_[slot_id];
  }
  std::size_t SlotCount() const { return common::kSlotCount; }

 private:
  // Keep slots heap-owned in one contiguous allocation so a stack-allocated
  // CacheEngine stays small and avoids 100003 per-slot heap allocations.
  std::unique_ptr<HashSlot[]> slots_;
};

}  // namespace cache
