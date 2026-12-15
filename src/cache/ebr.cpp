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

constexpr std::uint32_t kMembarrierAdvanceInterval = 256;
constexpr std::uint32_t kFallbackAdvanceInterval = 64;
constexpr std::size_t kReadySoftCap = 64;
constexpr std::size_t kThreadCacheSize = 4;

std::atomic<std::uint64_t> g_next_domain_id{1};

std::mutex& RegistryMutex() {
  static auto* mu = new std::mutex();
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
    std::vector<std::vector<RetiredItem>> ready_chunks;
    {
      std::lock_guard<std::mutex> reg_lock(RegistryMutex());
      for (const Registration& reg : entries) {
        EbrDomain* domain = reg.domain;
        ThreadSlot& slot = domain->slots_[reg.slot_idx];
        bool recycled = true;

        if (!slot.ready_to_free.empty()) {
          try {
            ready_chunks.emplace_back();
            ready_chunks.back().swap(slot.ready_to_free);
          } catch (...) {
            // Leave items in slot.ready_to_free and keep slot unrecycled for ~EbrDomain().
            recycled = false;
          }
        }

        for (std::size_t k = 0; k < kEpochRingSize; ++k) {
          if (slot.local_retired[k].empty()) continue;
          try {
            std::lock_guard<std::mutex> orphan_lock(domain->orphaned_mutex_);
            domain->orphaned_.push_back(
                OrphanBucket{slot.bucket_epoch[k], std::move(slot.local_retired[k])});
            slot.local_retired[k].clear();
          } catch (...) {
            // Keep slot unrecycled so ~EbrDomain() still drains unflushed items.
            recycled = false;
          }
        }

        slot.depth = 0;
        slot.retires_since_advance = 0;
        slot.epoch.store(0, std::memory_order_release);
        slot.owner = nullptr;
        if (recycled) slot.in_use = false;
      }
      entries.clear();
    }
    for (auto& chunk : ready_chunks) {
      DrainItems(chunk);
    }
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
    std::lock_guard<std::mutex> reg_lock(RegistryMutex());
    const std::size_t limit = high_water_.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < limit; ++i) {
      ThreadSlot& slot = slots_[i];
      if (slot.owner != nullptr) {
        auto& entries = slot.owner->entries;
        entries.erase(std::remove_if(entries.begin(), entries.end(),
                                     [this](const ThreadRegistry::Registration& reg) {
                                       return reg.domain_id == domain_id_;
                                     }),
                      entries.end());
        slot.owner = nullptr;
      }
      slot.in_use = false;
    }
  }

  const std::size_t limit = high_water_.load(std::memory_order_relaxed);
  for (std::size_t i = 0; i < limit; ++i) {
    ThreadSlot& slot = slots_[i];
    DrainItems(slot.ready_to_free);
    for (auto& bucket : slot.local_retired) {
      DrainItems(bucket);
    }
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
      std::lock_guard<std::mutex> reg_lock(RegistryMutex());
      for (const auto& entry : reg.entries) {
        if (entry.domain_id == domain_id_) {
          found = &slots_[entry.slot_idx];
          break;
        }
      }
      if (found == nullptr) {
        for (std::size_t i = 0; i < kMaxThreads; ++i) {
          if (!slots_[i].in_use) {
            reg.entries.push_back(ThreadRegistry::Registration{this, domain_id_, i});
            slots_[i].in_use = true;
            slots_[i].depth = 0;
            slots_[i].retires_since_advance = 0;
            slots_[i].owner = &reg;
            slots_[i].epoch.store(0, std::memory_order_release);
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

void EbrDomain::HarvestLocalBuckets(ThreadSlot* slot, std::uint64_t cur_epoch) {
  for (std::size_t k = 0; k < kEpochRingSize; ++k) {
    auto& bucket = slot->local_retired[k];
    if (!bucket.empty() && slot->bucket_epoch[k] + 3 <= cur_epoch) {
      slot->ready_to_free.insert(slot->ready_to_free.end(), bucket.begin(), bucket.end());
      bucket.clear();
    }
  }
}

void EbrDomain::Retire(void* ptr, DeleterFn deleter) {
  if (ptr == nullptr || deleter == nullptr) return;
  ThreadSlot* slot = GetOrRegisterSlot();
  const std::uint64_t g = global_epoch_.load(std::memory_order_seq_cst);
  if (slot == nullptr) {
    {
      std::lock_guard<std::mutex> orphan_lock(orphaned_mutex_);
      if (!orphaned_.empty() && orphaned_.back().epoch == g) {
        orphaned_.back().items.push_back(RetiredItem{ptr, deleter});
      } else {
        orphaned_.push_back(OrphanBucket{g, {RetiredItem{ptr, deleter}}});
      }
    }
    TryAdvanceEpoch(false);
    DrainOrphanedSafe(global_epoch_.load(std::memory_order_acquire));
    return;
  }

  // Trickle-free 1-2 safe items back into this thread's own allocator tcache
  // so small-object allocations stay L1-hot without burst-freeing contention.
  if (!slot->ready_to_free.empty()) {
    const RetiredItem item = slot->ready_to_free.back();
    slot->ready_to_free.pop_back();
    item.deleter(item.ptr);
    if (slot->ready_to_free.size() > kReadySoftCap) {
      const RetiredItem extra = slot->ready_to_free.back();
      slot->ready_to_free.pop_back();
      extra.deleter(extra.ptr);
    }
  }

  const std::size_t idx = static_cast<std::size_t>(g & (kEpochRingSize - 1));
  if (!slot->local_retired[idx].empty() && slot->bucket_epoch[idx] != g) {
    // Same ring slot from >= 4 epochs ago is guaranteed safe to harvest.
    HarvestLocalBuckets(slot, g);
  }
  slot->bucket_epoch[idx] = g;
  slot->local_retired[idx].push_back(RetiredItem{ptr, deleter});

  const std::uint32_t interval =
      use_membarrier_ ? kMembarrierAdvanceInterval : kFallbackAdvanceInterval;
  if (++slot->retires_since_advance >= interval) {
    slot->retires_since_advance = 0;
    TryAdvanceEpoch(false);
    HarvestLocalBuckets(slot, global_epoch_.load(std::memory_order_acquire));
  }
}

void EbrDomain::TryReclaim() {
  ThreadSlot* slot = GetOrRegisterSlot();
  const std::uint64_t initial_epoch = global_epoch_.load(std::memory_order_acquire);
  if (slot != nullptr) HarvestLocalBuckets(slot, initial_epoch);
  DrainOrphanedSafe(initial_epoch);

  auto has_pending = [&]() {
    if (slot != nullptr) {
      for (const auto& bucket : slot->local_retired) {
        if (!bucket.empty()) return true;
      }
    }
    std::lock_guard<std::mutex> orphan_lock(orphaned_mutex_);
    return !orphaned_.empty();
  };

  for (int attempt = 0; attempt < 3 && has_pending(); ++attempt) {
    TryAdvanceEpoch(true);
    const std::uint64_t g = global_epoch_.load(std::memory_order_acquire);
    if (slot != nullptr) HarvestLocalBuckets(slot, g);
    DrainOrphanedSafe(g);
  }
  if (slot != nullptr) {
    DrainItems(slot->ready_to_free);
  }
}

void EbrDomain::TryAdvanceEpoch(bool blocking) {
  std::unique_lock<std::mutex> lock(advance_mutex_, std::defer_lock);
  if (blocking) {
    lock.lock();
  } else if (!lock.try_lock()) {
    return;
  }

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
    const std::uint64_t e = slots_[i].epoch.load(load_order);
    if ((e & kActiveBit) != 0 && (e & ~kActiveBit) < cur) {
      return;
    }
  }

  global_epoch_.store(cur + 1, std::memory_order_seq_cst);
}

void EbrDomain::DrainOrphanedSafe(std::uint64_t cur_epoch) {
  std::vector<OrphanBucket> ready;
  {
    std::lock_guard<std::mutex> orphan_lock(orphaned_mutex_);
    if (orphaned_.empty()) return;
    auto it = orphaned_.begin();
    while (it != orphaned_.end()) {
      if (it->epoch + 3 <= cur_epoch) {
        ready.push_back(std::move(*it));
        it = orphaned_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& bucket : ready) {
    DrainItems(bucket.items);
  }
}

void EbrDomain::DrainItems(std::vector<RetiredItem>& items) noexcept {
  for (const RetiredItem& item : items) {
    if (item.ptr != nullptr && item.deleter != nullptr) {
      item.deleter(item.ptr);
    }
  }
  items.clear();
}

}  // namespace cache
