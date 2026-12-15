// GenMC weak-memory model verification of EbrDomain + HashSlot lock-free read
// protocol (RC11 & ARMv8):
//   - Slot registration via high_water_ CAS(release) + epoch store(0, release)
//   - Reader Enter() (global_epoch acquire -> slot.epoch seq_cst -> fence seq_cst)
//   - Reader root load(acquire) + payload read + Exit() (slot.epoch release)
//   - Writer PublishRootUnlocked (root seq_cst) -> Retire (global_epoch seq_cst)
//   - TryAdvanceEpoch (fence seq_cst -> overflow_readers seq_cst -> high_water acquire
//     -> slot.epoch seq_cst -> global_epoch store seq_cst)
//   - Safe reclamation check: epoch_retired + 3 <= cur_epoch => free(old_root)
//   - Overflow reader path (overflow_readers fetch_add acq_rel + fence seq_cst)
//   - Thread exit orphan handoff (slot.epoch release -> orphaned_ reclaim)
//
// Compile with -DMUTATE_WEAK_ENTER to confirm GenMC detects UAF when the reader
// Enter() StoreLoad barrier is weakened to relaxed.

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define MAX_SLOTS 2
#define ACTIVE_BIT (1ULL << 63)

typedef struct {
  int value;
} SlotRoot;

static _Atomic(uint64_t) g_epoch;
static _Atomic(size_t) g_high_water;
static _Atomic(size_t) g_overflow_readers;
static _Atomic(uint64_t) g_slot_epoch[MAX_SLOTS];
static _Atomic(SlotRoot*) g_hot_root;

static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_adv_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_slot_in_use[MAX_SLOTS];

static size_t register_slot(void) {
  pthread_mutex_lock(&g_reg_mu);
  size_t idx = MAX_SLOTS;
  for (size_t i = 0; i < MAX_SLOTS; ++i) {
    if (!g_slot_in_use[i]) {
      g_slot_in_use[i] = true;
      atomic_store_explicit(&g_slot_epoch[i], 0, memory_order_release);
      size_t hw = atomic_load_explicit(&g_high_water, memory_order_relaxed);
      while (hw < i + 1 &&
             !atomic_compare_exchange_weak_explicit(&g_high_water, &hw, i + 1, memory_order_release,
                                                    memory_order_relaxed)) {
      }
      idx = i;
      break;
    }
  }
  pthread_mutex_unlock(&g_reg_mu);
  return idx;
}

static void ebr_enter(size_t slot_idx, bool* used_overflow) {
  if (slot_idx >= MAX_SLOTS) {
    *used_overflow = true;
    atomic_fetch_add_explicit(&g_overflow_readers, 1, memory_order_acq_rel);
    atomic_thread_fence(memory_order_seq_cst);
    return;
  }
  *used_overflow = false;
  uint64_t g = atomic_load_explicit(&g_epoch, memory_order_acquire);
#ifdef MUTATE_WEAK_ENTER
  atomic_store_explicit(&g_slot_epoch[slot_idx], g | ACTIVE_BIT, memory_order_relaxed);
#else
  atomic_store_explicit(&g_slot_epoch[slot_idx], g | ACTIVE_BIT, memory_order_seq_cst);
  atomic_thread_fence(memory_order_seq_cst);
#endif
}

static void ebr_exit(size_t slot_idx, bool used_overflow) {
  if (used_overflow) {
    atomic_fetch_sub_explicit(&g_overflow_readers, 1, memory_order_release);
    return;
  }
  atomic_store_explicit(&g_slot_epoch[slot_idx], 0, memory_order_release);
}

static void try_advance_epoch(void) {
  pthread_mutex_lock(&g_adv_mu);
  uint64_t cur = atomic_load_explicit(&g_epoch, memory_order_relaxed);
  atomic_thread_fence(memory_order_seq_cst);
  if (atomic_load_explicit(&g_overflow_readers, memory_order_seq_cst) != 0) {
    pthread_mutex_unlock(&g_adv_mu);
    return;
  }
  size_t limit = atomic_load_explicit(&g_high_water, memory_order_acquire);
  for (size_t i = 0; i < limit; ++i) {
    uint64_t e = atomic_load_explicit(&g_slot_epoch[i], memory_order_seq_cst);
    if ((e & ACTIVE_BIT) != 0 && (e & ~ACTIVE_BIT) < cur) {
      pthread_mutex_unlock(&g_adv_mu);
      return;
    }
  }
  atomic_store_explicit(&g_epoch, cur + 1, memory_order_seq_cst);
  pthread_mutex_unlock(&g_adv_mu);
}

static void* reader_registered(void* arg) {
  (void)arg;
  size_t idx = register_slot();
  bool overflow = false;
  ebr_enter(idx, &overflow);
  SlotRoot* r = atomic_load_explicit(&g_hot_root, memory_order_acquire);
  if (r != NULL) {
    int v = r->value;
    assert(v == 10 || v == 20);
  }
  ebr_exit(idx, overflow);
  // Simulate thread exit unregistering slot
  if (!overflow) {
    pthread_mutex_lock(&g_reg_mu);
    atomic_store_explicit(&g_slot_epoch[idx], 0, memory_order_release);
    g_slot_in_use[idx] = false;
    pthread_mutex_unlock(&g_reg_mu);
  }
  return NULL;
}

static void* reader_overflow(void* arg) {
  (void)arg;
  bool overflow = false;
  ebr_enter(MAX_SLOTS, &overflow);
  SlotRoot* r = atomic_load_explicit(&g_hot_root, memory_order_acquire);
  if (r != NULL) {
    int v = r->value;
    assert(v == 10 || v == 20);
  }
  ebr_exit(MAX_SLOTS, overflow);
  return NULL;
}

int main(void) {
  atomic_init(&g_epoch, 3);
  atomic_init(&g_high_water, 0);
  atomic_init(&g_overflow_readers, 0);
  for (size_t i = 0; i < MAX_SLOTS; ++i) {
    atomic_init(&g_slot_epoch[i], 0);
    g_slot_in_use[i] = false;
  }

  SlotRoot* r1 = (SlotRoot*)malloc(sizeof(SlotRoot));
  r1->value = 10;
  atomic_init(&g_hot_root, r1);

  pthread_t t_reg, t_ovf;
  pthread_create(&t_reg, NULL, reader_registered, NULL);
  pthread_create(&t_ovf, NULL, reader_overflow, NULL);

  // Writer publishes r2 and retires r1 at epoch g_retire.
  SlotRoot* r2 = (SlotRoot*)malloc(sizeof(SlotRoot));
  r2->value = 20;
  atomic_store_explicit(&g_hot_root, r2, memory_order_seq_cst);
  uint64_t g_retire = atomic_load_explicit(&g_epoch, memory_order_seq_cst);

  // Attempt up to 3 epoch advances (exact TryReclaim logic); free r1 immediately
  // if epoch advanced by >= 3 (GenMC flags any UAF or data race with readers!).
  bool freed_r1 = false;
  for (int step = 0; step < 3; ++step) {
    try_advance_epoch();
    uint64_t now_e = atomic_load_explicit(&g_epoch, memory_order_acquire);
    if (!freed_r1 && g_retire + 3 <= now_e) {
      free(r1);
      freed_r1 = true;
    }
  }

  pthread_join(t_reg, NULL);
  pthread_join(t_ovf, NULL);

  if (!freed_r1) {
    free(r1);
  }
  free(r2);
  return 0;
}
