#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "cache/ebr.h"
#include "cache/hash_slot.h"
#include "cache/slot_root.h"
#include "common/hash.h"

namespace cache {

class CacheEngine {
 public:
  CacheEngine()
      : hot_roots_(std::make_unique<std::atomic<const SlotRoot*>[]>(common::kSlotCount)),
        slots_(std::make_unique<HashSlot[]>(common::kSlotCount)) {
    for (std::size_t i = 0; i < common::kSlotCount; ++i) {
      hot_roots_[i].store(nullptr, std::memory_order_relaxed);
      slots_[i].Bind(&hot_roots_[i], &ebr_);
    }
  }

  std::optional<RedisObject> Get(std::string_view key, std::uint64_t now_us) const {
    EbrGuard guard(ebr_);
    const SlotRoot* root = hot_roots_[common::SlotForKey(key)].load(std::memory_order_acquire);
    if (root == nullptr) return std::nullopt;
    const RedisObject* found = root->map.FindAs(key);
    if (found == nullptr || found->IsExpired(now_us)) return std::nullopt;
    return *found;
  }

  template <typename Fn>
  StringLookupStatus VisitString(std::string_view key, std::uint64_t now_us, Fn&& fn) const {
    EbrGuard guard(ebr_);
    const SlotRoot* root = hot_roots_[common::SlotForKey(key)].load(std::memory_order_acquire);
    return HashSlot::VisitStringInRoot(root, key, now_us, std::forward<Fn>(fn));
  }

  // Pipelined lock-free batch string lookup. Enters EBR once per batch and
  // prefetches the L2-resident hot_roots_ array and SlotRoot headers across a
  // 32-key window to overlap memory latency before probing ObjectMap in order.
  template <typename Fn>
  void GetBatchVisit(const std::string_view* keys, std::size_t count, std::uint64_t now_us,
                     Fn&& fn) const {
    if (count == 0) return;
    EbrGuard guard(ebr_);
    if (count == 1) {
      const SlotRoot* root =
          hot_roots_[common::SlotForKey(keys[0])].load(std::memory_order_acquire);
      const auto status = HashSlot::VisitStringInRoot(
          root, keys[0], now_us,
          [&](std::string_view val) { fn(std::size_t{0}, StringLookupStatus::kFound, val); });
      if (status != StringLookupStatus::kFound) {
        fn(std::size_t{0}, status, std::string_view{});
      }
      return;
    }

    constexpr std::size_t kChunk = 32;
    std::size_t slot_ids[kChunk];
    const SlotRoot* roots[kChunk];

    for (std::size_t base = 0; base < count; base += kChunk) {
      const std::size_t n = std::min(kChunk, count - base);

      std::size_t i = 0;
      for (; i + 4 <= n; i += 4) {
        const std::size_t s0 = common::SlotForKey(keys[base + i]);
        const std::size_t s1 = common::SlotForKey(keys[base + i + 1]);
        const std::size_t s2 = common::SlotForKey(keys[base + i + 2]);
        const std::size_t s3 = common::SlotForKey(keys[base + i + 3]);
        slot_ids[i] = s0;
        slot_ids[i + 1] = s1;
        slot_ids[i + 2] = s2;
        slot_ids[i + 3] = s3;
        __builtin_prefetch(&hot_roots_[s0], 0, 3);
        __builtin_prefetch(&hot_roots_[s1], 0, 3);
        __builtin_prefetch(&hot_roots_[s2], 0, 3);
        __builtin_prefetch(&hot_roots_[s3], 0, 3);
      }
      for (; i < n; ++i) {
        const std::size_t s = common::SlotForKey(keys[base + i]);
        slot_ids[i] = s;
        __builtin_prefetch(&hot_roots_[s], 0, 3);
      }

      for (std::size_t j = 0; j < n; ++j) {
        const SlotRoot* root = hot_roots_[slot_ids[j]].load(std::memory_order_acquire);
        roots[j] = root;
        if (root != nullptr) __builtin_prefetch(root, 0, 3);
      }

      for (std::size_t j = 0; j < n; ++j) {
        const std::size_t idx = base + j;
        const auto status = HashSlot::VisitStringInRoot(
            roots[j], keys[idx], now_us,
            [&](std::string_view val) { fn(idx, StringLookupStatus::kFound, val); });
        if (status != StringLookupStatus::kFound) {
          fn(idx, status, std::string_view{});
        }
      }
    }
  }

  WriteResult SetPlainString(std::string_view key, std::string_view value, std::uint64_t now_us) {
    return SlotForKey(key).SetPlainString(key, value, now_us);
  }
  void ForEachLiveObjectInSlot(
      std::size_t slot_id, std::uint64_t now_us,
      const std::function<void(const PackedString&, const RedisObject&)>& visitor) const {
    SlotById(slot_id).ForEachLiveObject(now_us, visitor);
  }
  template <typename Mutator, typename RecordBuilder>
  WriteResult MutateKey(std::string_view key, Mutator&& mutator, RecordBuilder&& build_record,
                        std::uint64_t now_us) {
    return SlotForKey(key).MutateKey(key, std::forward<Mutator>(mutator),
                                     std::forward<RecordBuilder>(build_record), now_us);
  }
  WriteResult Del(std::string_view key, std::uint64_t now_us) {
    return SlotForKey(key).Del(key, now_us);
  }
  std::size_t DeleteExpiredInSlot(std::size_t slot_id, std::size_t max_keys, std::uint64_t now_us) {
    return SlotById(slot_id).DeleteExpired(max_keys, now_us);
  }
  bool Expire(std::string_view key, std::int64_t seconds, std::uint64_t now_us) {
    return SlotForKey(key).Expire(key, seconds, now_us);
  }
  std::int64_t Ttl(std::string_view key, std::uint64_t now_us) const {
    const auto object = Get(key, now_us);
    if (!object) return -2;
    if (object->DeadlineUs() == 0) return -1;
    return static_cast<std::int64_t>((object->DeadlineUs() - now_us) / 1'000'000ULL);
  }
  void InstallSlotReplicaSnapshot(std::size_t slot_id, ObjectMap map, std::uint64_t seq) {
    SlotById(slot_id).InstallReplicaSnapshot(std::move(map), seq);
  }
  void MarkSlotReplicaAppliedSeq(std::size_t slot_id, std::uint64_t seq) {
    SlotById(slot_id).MarkReplicaAppliedSeq(seq);
  }
  void SetBinlogEnabled(bool enabled) {
    for (std::size_t i = 0; i < common::kSlotCount; ++i) slots_[i].SetLogWrites(enabled);
  }
  void DisableBinlog() { SetBinlogEnabled(false); }
  void TryReclaim() { ebr_.TryReclaim(); }

  HashSlot& SlotForKey(std::string_view key) { return slots_[common::SlotForKey(key)]; }
  const HashSlot& SlotForKey(std::string_view key) const { return slots_[common::SlotForKey(key)]; }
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
  // Destruction order (reverse of declaration): slots_ deletes live roots first,
  // then hot_roots_ frees the 781 KiB pointer table, then ebr_ drains retired roots.
  mutable EbrDomain ebr_;
  std::unique_ptr<std::atomic<const SlotRoot*>[]> hot_roots_;
  std::unique_ptr<HashSlot[]> slots_;
};

}  // namespace cache
