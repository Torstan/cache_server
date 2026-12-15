#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace cache {

// Asymmetric Epoch Based Reclamation (EBR) domain with per-thread retire queues
// and incremental trickle reclamation.
//
// Readers announce their current epoch in a 64-byte-aligned per-thread slot.
// On Linux (non-TSan) where SYS_membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)
// is available, reader Enter() executes only a relaxed store plus compiler
// fence, pushing the hardware barrier onto the infrequent epoch-advance path.
// On macOS, TSan, or restricted kernels, Enter() pairs a seq_cst store with a
// seq_cst fence to guarantee strict C++17/ARMv8.3 StoreLoad ordering.
//
// Writers retire into thread-local 4-epoch rings (no global mutex on Retire())
// and trickle-free 1-2 safe items per Retire() so allocator thread caches
// (such as glibc's 7-entry tcache) stay hot without burst-freeing contention.
class EbrDomain {
 public:
  using DeleterFn = void (*)(void*);

  struct RetiredItem {
    void* ptr = nullptr;
    DeleterFn deleter = nullptr;
  };

  static constexpr std::size_t kMaxThreads = 256;
  static constexpr std::size_t kEpochRingSize = 4;
  static constexpr std::uint64_t kActiveBit = std::uint64_t{1} << 63U;

  struct ThreadRegistry;

  struct alignas(64) ThreadSlot {
    std::atomic<std::uint64_t> epoch{0};
    std::uint32_t depth = 0;
    std::uint32_t retires_since_advance = 0;
    ThreadRegistry* owner = nullptr;
    bool in_use = false;
    // Per-thread 4-epoch ring and safe-to-free queue, touched exclusively by
    // the owning thread while registered (and by teardown under RegistryMutex).
    std::uint64_t bucket_epoch[kEpochRingSize]{};
    std::vector<RetiredItem> local_retired[kEpochRingSize];
    std::vector<RetiredItem> ready_to_free;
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
    if (++slot->depth == 1) {
      if (use_membarrier_) {
        const std::uint64_t g = global_epoch_.load(std::memory_order_relaxed);
        slot->epoch.store(g | kActiveBit, std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
      } else {
        const std::uint64_t g = global_epoch_.load(std::memory_order_acquire);
        slot->epoch.store(g | kActiveBit, std::memory_order_seq_cst);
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
    if (--slot->depth == 0) {
      slot->epoch.store(0, std::memory_order_release);
    }
  }

  // Retires an object that has already been unpublished with seq_cst ordering.
  void Retire(void* ptr, DeleterFn deleter);

  // Advances epochs (up to 3 steps) and reclaims all safe retired items owned
  // by the calling thread as well as orphaned items from exited threads.
  void TryReclaim();

  bool UsesMembarrier() const noexcept { return use_membarrier_; }

 private:
  struct OrphanBucket {
    std::uint64_t epoch = 0;
    std::vector<RetiredItem> items;
  };

  ThreadSlot* GetOrRegisterSlot() noexcept;
  ThreadSlot* RegisterSlotSlow() noexcept;
  void HarvestLocalBuckets(ThreadSlot* slot, std::uint64_t cur_epoch);
  void TryAdvanceEpoch(bool blocking);
  void DrainOrphanedSafe(std::uint64_t cur_epoch);
  static void DrainItems(std::vector<RetiredItem>& items) noexcept;

  // Cacheline 0: read-mostly hot fields accessed by readers.
  alignas(64) std::atomic<std::uint64_t> global_epoch_{3};
  std::uint64_t domain_id_ = 0;
  std::unique_ptr<ThreadSlot[]> slots_;
  bool use_membarrier_ = false;
  // Cacheline 1+: cold registration, epoch advancement, and orphan state.
  alignas(64) std::atomic<std::size_t> high_water_{0};
  std::atomic<std::size_t> overflow_readers_{0};
  std::mutex advance_mutex_;
  std::mutex orphaned_mutex_;
  std::vector<OrphanBucket> orphaned_;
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

// Shared process-level domain used only by standalone HashSlot instances
// created outside CacheEngine (e.g. unit tests).
EbrDomain& DefaultEbrDomain();

}  // namespace cache
