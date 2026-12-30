#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "common/safety_annotations.h"

namespace cache {

#if defined(__APPLE__) && defined(__aarch64__)
inline constexpr std::size_t kCacheLineSize = 128;
#else
inline constexpr std::size_t kCacheLineSize = 64;
#endif

// Asymmetric Epoch Based Reclamation (EBR) domain with per-thread wait-free
// SPSC retire rings and off-worker background reclamation.
//
// Readers announce their current epoch in a cacheline-isolated per-thread slot.
// On Linux (non-TSan) where SYS_membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)
// is available, reader Enter() executes only a relaxed store plus compiler
// fence, pushing the hardware barrier onto the infrequent background advance.
// On macOS, TSan, or restricted kernels, Enter() pairs a seq_cst store with a
// seq_cst fence to guarantee strict C++20/ARMv8.3 StoreLoad ordering.
//
// Writers append retired pointers into their own bounded lock-free SPSC ring
// (zero heap allocation, zero mutex, zero destructor work, and zero membarrier
// on the business thread). The background reclaimer thread (or TryReclaim())
// advances epochs and runs destructors outside all locks.
class EbrDomain {
 public:
  using DeleterFn = void (*)(void*);

  struct RetiredItem {
    void* ptr = nullptr;
    DeleterFn deleter = nullptr;
  };

  struct StampedRetiredItem {
    void* ptr = nullptr;
    DeleterFn deleter = nullptr;
    std::uint64_t epoch = 0;
  };

  static constexpr std::size_t kMaxThreads = 256;
  static constexpr std::size_t kRetireRingCapacity = 4096;
  static constexpr std::size_t kRetireRingMask = kRetireRingCapacity - 1;
  static constexpr std::uint64_t kActiveBit = std::uint64_t{1} << 63U;

  struct ThreadRegistry;

  struct alignas(kCacheLineSize) ThreadSlot {
    struct alignas(kCacheLineSize) ReaderLine {
      std::atomic<std::uint64_t> epoch{0};
      ThreadRegistry* owner = nullptr;
      std::uint32_t depth = 0;
      bool in_use = false;
    };
    struct alignas(kCacheLineSize) ProducerLine {
      std::atomic<std::uint64_t> ring_tail{0};
      std::uint64_t cached_head = 0;
      StampedRetiredItem* ring = nullptr;
    };
    struct alignas(kCacheLineSize) ConsumerLine {
      std::atomic<std::uint64_t> ring_head{0};
      std::unique_ptr<StampedRetiredItem[]> ring_storage;
    };

    ReaderLine reader;
    ProducerLine producer;
    ConsumerLine consumer;
  };

  EbrDomain();
  ~EbrDomain();

  EbrDomain(const EbrDomain&) = delete;
  EbrDomain& operator=(const EbrDomain&) = delete;
  EbrDomain(EbrDomain&&) = delete;
  EbrDomain& operator=(EbrDomain&&) = delete;

  ThreadSlot* Enter(bool* used_overflow) noexcept {
    ThreadSlot* slot = GetOrRegisterSlot();
    if (slot == nullptr) {
      *used_overflow = true;
      overflow_readers_.fetch_add(1, std::memory_order_acq_rel);
      std::atomic_thread_fence(std::memory_order_seq_cst);
      return nullptr;
    }
    *used_overflow = false;
    if (++slot->reader.depth == 1) {
      if (use_membarrier_) {
        const std::uint64_t g = global_epoch_.load(std::memory_order_relaxed);
        slot->reader.epoch.store(g | kActiveBit, std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
      } else {
        const std::uint64_t g = global_epoch_.load(std::memory_order_acquire);
        slot->reader.epoch.store(g | kActiveBit, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
      }
    }
    return slot;
  }

  void Exit(ThreadSlot* slot, bool used_overflow) noexcept {
    if (used_overflow) {
      overflow_readers_.fetch_sub(1, std::memory_order_release);
      return;
    }
    if (--slot->reader.depth == 0) {
      slot->reader.epoch.store(0, std::memory_order_release);
    }
  }

  // Retires an object that has already been unpublished with seq_cst ordering.
  // Fast path is wait-free O(1) with zero allocation and zero deleter execution.
  void Retire(void* ptr, DeleterFn deleter);

  // Advances at most 1 epoch (only if pending items exist) and reclaims all
  // currently safe retired items across all threads and orphans outside locks.
  void ReclaimStep() CACHE_EXCLUDES(reclaim_mutex_, orphaned_mutex_);

  // Advances epochs (up to 3 steps) and reclaims all safe retired items across
  // all registered thread rings and exited-thread orphans.
  void TryReclaim() CACHE_EXCLUDES(reclaim_mutex_, orphaned_mutex_);

 private:
  struct OrphanBucket {
    std::uint64_t epoch = 0;
    std::vector<RetiredItem> items;
  };

  ThreadSlot* GetOrRegisterSlot() noexcept;
  ThreadSlot* RegisterSlotSlow() noexcept;
  void RetireSlow(ThreadSlot* slot, void* ptr, DeleterFn deleter, std::uint64_t epoch)
      CACHE_EXCLUDES(reclaim_mutex_, orphaned_mutex_);
  void PushOrphan(void* ptr, DeleterFn deleter, std::uint64_t epoch)
      CACHE_EXCLUDES(orphaned_mutex_);
  bool HasPendingFast() const noexcept;
  bool HasPendingUnlocked() const CACHE_REQUIRES(reclaim_mutex_) CACHE_EXCLUDES(orphaned_mutex_);
  void TryAdvanceEpochUnlocked() CACHE_REQUIRES(reclaim_mutex_);
  void CollectSafeUnlocked(std::uint64_t cur_epoch, std::vector<RetiredItem>* out)
      CACHE_REQUIRES(reclaim_mutex_) CACHE_EXCLUDES(orphaned_mutex_);
  void ExecuteReclaimPassesLocked(int max_advances, std::vector<RetiredItem>* ready)
      CACHE_REQUIRES(reclaim_mutex_) CACHE_EXCLUDES(orphaned_mutex_);
  void RunReclaimPasses(int max_advances, bool blocking)
      CACHE_EXCLUDES(reclaim_mutex_, orphaned_mutex_);
  static void DrainItems(std::vector<RetiredItem>& items) noexcept;

  // Cacheline 0: read-mostly hot fields accessed by readers.
  alignas(kCacheLineSize) std::atomic<std::uint64_t> global_epoch_{3};
  std::uint64_t domain_id_ = 0;
  std::unique_ptr<ThreadSlot[]> slots_;
  bool use_membarrier_ = false;
  // Cacheline 1+: cold registration, epoch advancement, and orphan state.
  // Lock order: RegistryMutex() -> reclaim_mutex_ -> orphaned_mutex_.
  alignas(kCacheLineSize) std::atomic<std::size_t> high_water_{0};
  std::atomic<std::size_t> overflow_readers_{0};
  std::atomic<bool> has_orphans_{false};
  mutable common::Mutex reclaim_mutex_ CACHE_ACQUIRED_BEFORE(orphaned_mutex_);
  mutable common::Mutex orphaned_mutex_;
  std::vector<OrphanBucket> orphaned_ CACHE_GUARDED_BY(orphaned_mutex_);
};

// Scoped reentrant reader guard for an EbrDomain.
class EbrGuard {
 public:
  explicit EbrGuard(EbrDomain& domain) noexcept : domain_(&domain) {
    slot_ = domain.Enter(&used_overflow_);
  }
  ~EbrGuard() { domain_->Exit(slot_, used_overflow_); }

  EbrGuard(const EbrGuard&) = delete;
  EbrGuard& operator=(const EbrGuard&) = delete;
  EbrGuard(EbrGuard&&) = delete;
  EbrGuard& operator=(EbrGuard&&) = delete;

 private:
  EbrDomain* domain_;
  EbrDomain::ThreadSlot* slot_ = nullptr;
  bool used_overflow_ = false;
};

}  // namespace cache
