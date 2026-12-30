#include "cache/ebr.h"

#include <algorithm>
#include <utility>

#if defined(__SANITIZE_THREAD__)
#define CACHE_EBR_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define CACHE_EBR_TSAN 1
#endif
#endif

#if defined(__linux__) && !defined(CACHE_EBR_TSAN) && __has_include(<linux/membarrier.h>)
#include <linux/membarrier.h>
#include <sys/syscall.h>
#include <unistd.h>
#define CACHE_EBR_HAS_LINUX_MEMBARRIER 1
#endif

namespace cache {
namespace {

constexpr std::size_t kThreadCacheSize = 4;

std::atomic<std::uint64_t> g_next_domain_id{1};

common::Mutex& RegistryMutex() {
  static auto* mu = new common::Mutex();
  return *mu;
}

bool TryRegisterProcessMembarrier() noexcept {
#if defined(CACHE_EBR_HAS_LINUX_MEMBARRIER) && defined(SYS_membarrier) && \
    defined(MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED) &&                 \
    defined(MEMBARRIER_CMD_PRIVATE_EXPEDITED)
  static const bool registered = []() noexcept {
    return ::syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0) == 0;
  }();
  return registered;
#else
  return false;
#endif
}

void IssueProcessMembarrier() noexcept {
#if defined(CACHE_EBR_HAS_LINUX_MEMBARRIER) && defined(SYS_membarrier) && \
    defined(MEMBARRIER_CMD_PRIVATE_EXPEDITED)
  (void)::syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0);
#endif
}

}  // namespace

struct EbrDomain::ThreadRegistry {
  struct Registration {
    EbrDomain* domain = nullptr;
    std::uint64_t domain_id = 0;
    std::size_t slot_idx = 0;
  };

  struct CacheEntry {
    std::uint64_t domain_id = 0;
    ThreadSlot* slot = nullptr;
  };

  // Hot thread-local MRU cache; touched exclusively by the owning thread.
  CacheEntry cache[kThreadCacheSize]{};
  // Protected by RegistryMutex().
  std::vector<Registration> entries;

  ~ThreadRegistry() noexcept {
    common::MutexLock reg_lock(RegistryMutex());
    for (const Registration& reg : entries) {
      EbrDomain* domain = reg.domain;
      common::MutexLock reclaim_lock(domain->reclaim_mutex_);
      ThreadSlot& slot = domain->slots_[reg.slot_idx];
      bool recycled = true;

      std::uint64_t head = slot.consumer.ring_head.load(std::memory_order_relaxed);
      const std::uint64_t tail = slot.producer.ring_tail.load(std::memory_order_acquire);
      const StampedRetiredItem* ring = slot.consumer.ring_storage.get();
      if (head < tail && ring != nullptr) {
        try {
          common::MutexLock orphan_lock(domain->orphaned_mutex_);
          while (head < tail) {
            const StampedRetiredItem& item = ring[static_cast<std::size_t>(head & kRetireRingMask)];
            if (!domain->orphaned_.empty() && domain->orphaned_.back().epoch == item.epoch) {
              domain->orphaned_.back().items.push_back(RetiredItem{item.ptr, item.deleter});
            } else {
              domain->orphaned_.push_back(
                  OrphanBucket{item.epoch, {RetiredItem{item.ptr, item.deleter}}});
            }
            domain->has_orphans_.store(true, std::memory_order_release);
            ++head;
          }
          slot.consumer.ring_head.store(0, std::memory_order_relaxed);
          slot.producer.ring_tail.store(0, std::memory_order_relaxed);
          slot.producer.cached_head = 0;
        } catch (...) {
          // Leave unflushed items in slot.ring and keep slot unrecycled for ~EbrDomain().
          slot.consumer.ring_head.store(head, std::memory_order_release);
          recycled = false;
        }
      } else {
        slot.consumer.ring_head.store(0, std::memory_order_relaxed);
        slot.producer.ring_tail.store(0, std::memory_order_relaxed);
        slot.producer.cached_head = 0;
      }

      slot.reader.depth = 0;
      slot.reader.epoch.store(0, std::memory_order_release);
      slot.reader.owner = nullptr;
      if (recycled) slot.reader.in_use = false;
    }
    entries.clear();
  }
};

namespace {

EbrDomain::ThreadRegistry& CurrentThreadRegistry() noexcept {
  thread_local EbrDomain::ThreadRegistry registry;
  return registry;
}

}  // namespace

EbrDomain::EbrDomain()
    : domain_id_(g_next_domain_id.fetch_add(1, std::memory_order_relaxed)),
      slots_(std::make_unique<ThreadSlot[]>(kMaxThreads)),
      use_membarrier_(TryRegisterProcessMembarrier()) {}

EbrDomain::~EbrDomain() {
  {
    common::MutexLock reg_lock(RegistryMutex());
    const std::size_t limit = high_water_.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < limit; ++i) {
      ThreadSlot& slot = slots_[i];
      if (slot.reader.owner != nullptr) {
        auto& entries = slot.reader.owner->entries;
        entries.erase(std::remove_if(entries.begin(), entries.end(),
                                     [this](const ThreadRegistry::Registration& reg) {
                                       return reg.domain_id == domain_id_;
                                     }),
                      entries.end());
        slot.reader.owner = nullptr;
      }
      slot.reader.in_use = false;
    }
  }

  const std::size_t limit = high_water_.load(std::memory_order_relaxed);
  for (std::size_t i = 0; i < limit; ++i) {
    ThreadSlot& slot = slots_[i];
    const StampedRetiredItem* ring = slot.consumer.ring_storage.get();
    if (ring == nullptr) continue;
    std::uint64_t head = slot.consumer.ring_head.load(std::memory_order_relaxed);
    const std::uint64_t tail = slot.producer.ring_tail.load(std::memory_order_acquire);
    while (head < tail) {
      const StampedRetiredItem& item = ring[static_cast<std::size_t>(head & kRetireRingMask)];
      if (item.ptr != nullptr && item.deleter != nullptr) {
        item.deleter(item.ptr);
      }
      ++head;
    }
    slot.consumer.ring_head.store(head, std::memory_order_relaxed);
  }
  for (auto& orphan : orphaned_) {
    DrainItems(orphan.items);
  }
  orphaned_.clear();
}

EbrDomain::ThreadSlot* EbrDomain::GetOrRegisterSlot() noexcept {
  ThreadRegistry& reg = CurrentThreadRegistry();
  for (std::size_t i = 0; i < kThreadCacheSize; ++i) {
    if (reg.cache[i].domain_id == domain_id_) {
      ThreadSlot* slot = reg.cache[i].slot;
      if (i != 0) {
        std::swap(reg.cache[0], reg.cache[i]);
      }
      return slot;
    }
  }
  return RegisterSlotSlow();
}

EbrDomain::ThreadSlot* EbrDomain::RegisterSlotSlow() noexcept {
  try {
    ThreadRegistry& reg = CurrentThreadRegistry();
    ThreadSlot* found = nullptr;
    {
      common::MutexLock reg_lock(RegistryMutex());
      for (const auto& entry : reg.entries) {
        if (entry.domain_id == domain_id_) {
          found = &slots_[entry.slot_idx];
          break;
        }
      }
      if (found == nullptr) {
        for (std::size_t i = 0; i < kMaxThreads; ++i) {
          if (!slots_[i].reader.in_use) {
            if (!slots_[i].consumer.ring_storage) {
              slots_[i].consumer.ring_storage =
                  std::make_unique<StampedRetiredItem[]>(kRetireRingCapacity);
              slots_[i].producer.ring = slots_[i].consumer.ring_storage.get();
            }
            reg.entries.push_back(ThreadRegistry::Registration{this, domain_id_, i});
            slots_[i].reader.in_use = true;
            slots_[i].reader.depth = 0;
            slots_[i].producer.cached_head = 0;
            slots_[i].consumer.ring_head.store(0, std::memory_order_relaxed);
            slots_[i].producer.ring_tail.store(0, std::memory_order_relaxed);
            slots_[i].reader.owner = &reg;
            slots_[i].reader.epoch.store(0, std::memory_order_release);
            std::size_t hw = high_water_.load(std::memory_order_relaxed);
            while (hw < i + 1 &&
                   !high_water_.compare_exchange_weak(hw, i + 1, std::memory_order_release,
                                                      std::memory_order_relaxed)) {
            }
            found = &slots_[i];
            break;
          }
        }
      }
    }
    if (found != nullptr) {
      for (std::size_t i = kThreadCacheSize - 1; i > 0; --i) {
        reg.cache[i] = reg.cache[i - 1];
      }
      reg.cache[0] = ThreadRegistry::CacheEntry{domain_id_, found};
    }
    return found;
  } catch (...) {
    return nullptr;
  }
}

void EbrDomain::PushOrphan(void* ptr, DeleterFn deleter, std::uint64_t epoch) {
  common::MutexLock orphan_lock(orphaned_mutex_);
  if (!orphaned_.empty() && orphaned_.back().epoch == epoch) {
    orphaned_.back().items.push_back(RetiredItem{ptr, deleter});
  } else {
    orphaned_.push_back(OrphanBucket{epoch, {RetiredItem{ptr, deleter}}});
  }
  has_orphans_.store(true, std::memory_order_release);
}

void EbrDomain::RetireSlow(ThreadSlot* slot, void* ptr, DeleterFn deleter, std::uint64_t epoch) {
  // Ring is full (burst faster than background reclaimer, or standalone test
  // without background thread). Try non-blocking reclaim passes to free space;
  // fall back to orphaned_ if another thread holds reclaim_mutex_ or a reader
  // pins an old epoch.
  RunReclaimPasses(3, false);
  const std::uint64_t tail = slot->producer.ring_tail.load(std::memory_order_relaxed);
  slot->producer.cached_head = slot->consumer.ring_head.load(std::memory_order_acquire);
  if (tail - slot->producer.cached_head < kRetireRingCapacity) {
    slot->producer.ring[static_cast<std::size_t>(tail & kRetireRingMask)] =
        StampedRetiredItem{ptr, deleter, epoch};
    slot->producer.ring_tail.store(tail + 1, std::memory_order_release);
    return;
  }
  PushOrphan(ptr, deleter, epoch);
}

void EbrDomain::Retire(void* ptr, DeleterFn deleter) {
  if (ptr == nullptr || deleter == nullptr) return;
  ThreadSlot* slot = GetOrRegisterSlot();
  const std::uint64_t g = global_epoch_.load(std::memory_order_seq_cst);
  if (slot == nullptr) {
    PushOrphan(ptr, deleter, g);
    RunReclaimPasses(1, false);
    return;
  }

  const std::uint64_t tail = slot->producer.ring_tail.load(std::memory_order_relaxed);
  if (tail - slot->producer.cached_head >= kRetireRingCapacity) {
    slot->producer.cached_head = slot->consumer.ring_head.load(std::memory_order_acquire);
    if (tail - slot->producer.cached_head >= kRetireRingCapacity) {
      RetireSlow(slot, ptr, deleter, g);
      return;
    }
  }
  slot->producer.ring[static_cast<std::size_t>(tail & kRetireRingMask)] =
      StampedRetiredItem{ptr, deleter, g};
  slot->producer.ring_tail.store(tail + 1, std::memory_order_release);
}

bool EbrDomain::HasPendingFast() const noexcept {
  if (has_orphans_.load(std::memory_order_acquire)) return true;
  const std::size_t limit = high_water_.load(std::memory_order_acquire);
  for (std::size_t i = 0; i < limit; ++i) {
    const ThreadSlot& slot = slots_[i];
    const std::uint64_t head = slot.consumer.ring_head.load(std::memory_order_acquire);
    const std::uint64_t tail = slot.producer.ring_tail.load(std::memory_order_acquire);
    if (head < tail) return true;
  }
  return false;
}

bool EbrDomain::HasPendingUnlocked() const {
  const std::size_t limit = high_water_.load(std::memory_order_acquire);
  for (std::size_t i = 0; i < limit; ++i) {
    const ThreadSlot& slot = slots_[i];
    const std::uint64_t head = slot.consumer.ring_head.load(std::memory_order_relaxed);
    const std::uint64_t tail = slot.producer.ring_tail.load(std::memory_order_acquire);
    if (head < tail) return true;
  }
  common::MutexLock orphan_lock(orphaned_mutex_);
  return !orphaned_.empty();
}

void EbrDomain::CollectSafeUnlocked(std::uint64_t cur_epoch, std::vector<RetiredItem>* out) {
  const std::size_t limit = high_water_.load(std::memory_order_acquire);
  for (std::size_t i = 0; i < limit; ++i) {
    ThreadSlot& slot = slots_[i];
    const std::uint64_t head = slot.consumer.ring_head.load(std::memory_order_relaxed);
    const std::uint64_t tail = slot.producer.ring_tail.load(std::memory_order_acquire);
    const StampedRetiredItem* ring = slot.consumer.ring_storage.get();
    if (head == tail || ring == nullptr) continue;

    std::uint64_t consumed = head;
    while (consumed < tail) {
      const StampedRetiredItem& item = ring[static_cast<std::size_t>(consumed & kRetireRingMask)];
      // Epochs within one thread's ring are monotonically non-decreasing.
      if (item.epoch + 3 > cur_epoch) break;
      out->push_back(RetiredItem{item.ptr, item.deleter});
      ++consumed;
    }
    if (consumed != head) {
      slot.consumer.ring_head.store(consumed, std::memory_order_release);
    }
  }

  common::MutexLock orphan_lock(orphaned_mutex_);
  if (orphaned_.empty()) return;
  auto it = orphaned_.begin();
  while (it != orphaned_.end()) {
    if (it->epoch + 3 <= cur_epoch) {
      out->insert(out->end(), it->items.begin(), it->items.end());
      it = orphaned_.erase(it);
    } else {
      ++it;
    }
  }
  if (orphaned_.empty()) {
    has_orphans_.store(false, std::memory_order_release);
  }
}

void EbrDomain::TryAdvanceEpochUnlocked() {
  const std::uint64_t cur = global_epoch_.load(std::memory_order_relaxed);
  if (use_membarrier_) {
    IssueProcessMembarrier();
  } else {
    std::atomic_thread_fence(std::memory_order_seq_cst);
  }
  const std::memory_order load_order =
      use_membarrier_ ? std::memory_order_acquire : std::memory_order_seq_cst;

  if (overflow_readers_.load(load_order) != 0) {
    return;
  }
  const std::size_t limit = high_water_.load(std::memory_order_acquire);
  for (std::size_t i = 0; i < limit; ++i) {
    const std::uint64_t e = slots_[i].reader.epoch.load(load_order);
    if ((e & kActiveBit) != 0 && (e & ~kActiveBit) < cur) {
      return;
    }
  }

  global_epoch_.store(cur + 1, std::memory_order_seq_cst);
}

void EbrDomain::ExecuteReclaimPassesLocked(int max_advances, std::vector<RetiredItem>* ready) {
  const std::uint64_t initial_epoch = global_epoch_.load(std::memory_order_acquire);
  CollectSafeUnlocked(initial_epoch, ready);

  for (int attempt = 0; attempt < max_advances && HasPendingUnlocked(); ++attempt) {
    TryAdvanceEpochUnlocked();
    const std::uint64_t g = global_epoch_.load(std::memory_order_acquire);
    CollectSafeUnlocked(g, ready);
  }
}

void EbrDomain::RunReclaimPasses(int max_advances, bool blocking) {
  std::vector<RetiredItem> ready;
  if (blocking) {
    common::MutexLock lock(reclaim_mutex_);
    ExecuteReclaimPassesLocked(max_advances, &ready);
  } else if (reclaim_mutex_.try_lock()) {
    try {
      ExecuteReclaimPassesLocked(max_advances, &ready);
    } catch (...) {
      reclaim_mutex_.unlock();
      throw;
    }
    reclaim_mutex_.unlock();
  } else {
    return;
  }
  // Execute all destructors outside every EBR lock.
  DrainItems(ready);
}

void EbrDomain::ReclaimStep() {
  if (!HasPendingFast()) return;
  RunReclaimPasses(1, true);
}

void EbrDomain::TryReclaim() { RunReclaimPasses(3, true); }

void EbrDomain::DrainItems(std::vector<RetiredItem>& items) noexcept {
  for (const RetiredItem& item : items) {
    if (item.ptr != nullptr && item.deleter != nullptr) {
      item.deleter(item.ptr);
    }
  }
  items.clear();
}

}  // namespace cache
