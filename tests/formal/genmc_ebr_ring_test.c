// GenMC weak-memory model verification of EbrDomain's per-thread lock-free
// SPSC retire ring, overflow-to-orphan fallback, HasPendingFast() probe,
// background CollectSafeUnlocked(), and thread-exit orphan handoff (RC11 & ARMv8):
//   - Producer Retire() publishes (ptr, epoch) into a 1-slot SPSC ring with
//     ring_tail release; wraps around only after observing ring_head acquire
//   - When ring is full, RetireSlow() attempts non-blocking reclaim and falls
//     back to orphaned_ + has_orphans_ release
//   - Background reclaimer probes HasPendingFast() lock-free, advances epoch,
//     collects safe items (epoch + 3 <= cur_epoch), publishes ring_head release,
//     and frees outside all locks
//   - Exiting producer flushes unread ring entries to orphaned_ under
//     reg_mu -> reclaim_mu -> orphan_mu while background reclaimer runs concurrently
//   - Concurrent reader guards SlotRoot dereference across all mutations
//   - Every retired SlotRoot must be freed exactly once with zero UAF / data races
//
// Compile with -DMUTATE_WEAK_RING to confirm GenMC detects the data race on the
// SPSC ring when ring_tail/ring_head release-acquire ordering is weakened.

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define RING_CAP 1
#define RING_MASK (RING_CAP - 1)
#define ACTIVE_BIT (1ULL << 63)
#define MAX_ORPHANS 4

typedef struct {
  int value;
  int id;
} SlotRoot;

static _Atomic(uint64_t) g_epoch;
static _Atomic(SlotRoot*) g_hot_root;
static _Atomic(bool) g_has_orphans;

// Reader slot epoch (Slot 1 in production; producer never calls Enter() here).
static _Atomic(uint64_t) g_reader_epoch;
static _Atomic(uint64_t) g_ring_head;
static _Atomic(uint64_t) g_ring_tail;
static uint64_t g_cached_head;
static SlotRoot* g_ring_ptr[RING_CAP];
static uint64_t g_ring_epoch[RING_CAP];

static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_reclaim_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_orphan_mu = PTHREAD_MUTEX_INITIALIZER;

static SlotRoot* g_orphan_ptr[MAX_ORPHANS];
static uint64_t g_orphan_epoch[MAX_ORPHANS];
static size_t g_orphan_count;

static _Atomic(int) g_freed_count[2];

static void free_root(SlotRoot* r) {
  int prev = atomic_fetch_add_explicit(&g_freed_count[r->id], 1, memory_order_relaxed);
  assert(prev == 0);
  free(r);
}

static void push_orphan(SlotRoot* ptr, uint64_t epoch) {
  pthread_mutex_lock(&g_orphan_mu);
  assert(g_orphan_count < MAX_ORPHANS);
  g_orphan_ptr[g_orphan_count] = ptr;
  g_orphan_epoch[g_orphan_count] = epoch;
  g_orphan_count++;
  atomic_store_explicit(&g_has_orphans, true, memory_order_release);
  pthread_mutex_unlock(&g_orphan_mu);
}

static bool has_pending_fast(void) {
  if (atomic_load_explicit(&g_has_orphans, memory_order_acquire)) return true;
  uint64_t head = atomic_load_explicit(&g_ring_head, memory_order_acquire);
  uint64_t tail = atomic_load_explicit(&g_ring_tail, memory_order_acquire);
  return head < tail;
}

static bool has_pending_unlocked(void) {
  uint64_t head = atomic_load_explicit(&g_ring_head, memory_order_relaxed);
  uint64_t tail = atomic_load_explicit(&g_ring_tail, memory_order_acquire);
  if (head < tail) return true;
  pthread_mutex_lock(&g_orphan_mu);
  bool non_empty = g_orphan_count > 0;
  pthread_mutex_unlock(&g_orphan_mu);
  return non_empty;
}

static void try_advance_epoch_unlocked(void) {
  uint64_t cur = atomic_load_explicit(&g_epoch, memory_order_relaxed);
  atomic_thread_fence(memory_order_seq_cst);
  uint64_t e = atomic_load_explicit(&g_reader_epoch, memory_order_seq_cst);
  if ((e & ACTIVE_BIT) != 0 && (e & ~ACTIVE_BIT) < cur) {
    return;
  }
  atomic_store_explicit(&g_epoch, cur + 1, memory_order_seq_cst);
}

static size_t collect_safe_unlocked(uint64_t cur_epoch, SlotRoot** ready) {
  size_t n_ready = 0;
  uint64_t head = atomic_load_explicit(&g_ring_head, memory_order_relaxed);
#ifdef MUTATE_WEAK_RING
  uint64_t tail = atomic_load_explicit(&g_ring_tail, memory_order_relaxed);
#else
  uint64_t tail = atomic_load_explicit(&g_ring_tail, memory_order_acquire);
#endif
  uint64_t consumed = head;
  while (consumed < tail) {
    size_t idx = (size_t)(consumed & RING_MASK);
    uint64_t ep = g_ring_epoch[idx];
    if (ep + 3 > cur_epoch) break;
    ready[n_ready++] = g_ring_ptr[idx];
    consumed++;
  }
  if (consumed != head) {
#ifdef MUTATE_WEAK_RING
    atomic_store_explicit(&g_ring_head, consumed, memory_order_relaxed);
#else
    atomic_store_explicit(&g_ring_head, consumed, memory_order_release);
#endif
  }

  pthread_mutex_lock(&g_orphan_mu);
  size_t write_idx = 0;
  for (size_t i = 0; i < g_orphan_count; ++i) {
    if (g_orphan_epoch[i] + 3 <= cur_epoch) {
      ready[n_ready++] = g_orphan_ptr[i];
    } else {
      g_orphan_ptr[write_idx] = g_orphan_ptr[i];
      g_orphan_epoch[write_idx] = g_orphan_epoch[i];
      write_idx++;
    }
  }
  g_orphan_count = write_idx;
  if (g_orphan_count == 0) {
    atomic_store_explicit(&g_has_orphans, false, memory_order_release);
  }
  pthread_mutex_unlock(&g_orphan_mu);
  return n_ready;
}

static void run_reclaim_passes(int max_advances, bool blocking) {
  SlotRoot* ready[MAX_ORPHANS];
  size_t n_ready = 0;
  if (blocking) {
    pthread_mutex_lock(&g_reclaim_mu);
  } else if (pthread_mutex_trylock(&g_reclaim_mu) != 0) {
    return;
  }

  uint64_t initial = atomic_load_explicit(&g_epoch, memory_order_acquire);
  n_ready += collect_safe_unlocked(initial, ready + n_ready);
  for (int step = 0; step < max_advances && has_pending_unlocked(); ++step) {
    try_advance_epoch_unlocked();
    uint64_t now_e = atomic_load_explicit(&g_epoch, memory_order_acquire);
    n_ready += collect_safe_unlocked(now_e, ready + n_ready);
  }
  pthread_mutex_unlock(&g_reclaim_mu);

  for (size_t i = 0; i < n_ready; ++i) {
    free_root(ready[i]);
  }
}

static void retire_root(SlotRoot* ptr) {
  uint64_t g = atomic_load_explicit(&g_epoch, memory_order_seq_cst);
  uint64_t tail = atomic_load_explicit(&g_ring_tail, memory_order_relaxed);
  if (tail - g_cached_head >= RING_CAP) {
#ifdef MUTATE_WEAK_RING
    g_cached_head = atomic_load_explicit(&g_ring_head, memory_order_relaxed);
#else
    g_cached_head = atomic_load_explicit(&g_ring_head, memory_order_acquire);
#endif
    if (tail - g_cached_head >= RING_CAP) {
      // RetireSlow: non-blocking reclaim attempt, re-check ring, else push orphan.
      run_reclaim_passes(3, false);
      tail = atomic_load_explicit(&g_ring_tail, memory_order_relaxed);
#ifdef MUTATE_WEAK_RING
      g_cached_head = atomic_load_explicit(&g_ring_head, memory_order_relaxed);
#else
      g_cached_head = atomic_load_explicit(&g_ring_head, memory_order_acquire);
#endif
      if (tail - g_cached_head >= RING_CAP) {
        push_orphan(ptr, g);
        return;
      }
    }
  }
  size_t idx = (size_t)(tail & RING_MASK);
  g_ring_ptr[idx] = ptr;
  g_ring_epoch[idx] = g;
#ifdef MUTATE_WEAK_RING
  atomic_store_explicit(&g_ring_tail, tail + 1, memory_order_relaxed);
#else
  atomic_store_explicit(&g_ring_tail, tail + 1, memory_order_release);
#endif
}

static void producer_exit_flush(void) {
  // Lock order: g_reg_mu -> g_reclaim_mu -> g_orphan_mu (matches ~ThreadRegistry).
  pthread_mutex_lock(&g_reg_mu);
  pthread_mutex_lock(&g_reclaim_mu);
  uint64_t head = atomic_load_explicit(&g_ring_head, memory_order_relaxed);
  uint64_t tail = atomic_load_explicit(&g_ring_tail, memory_order_acquire);
  if (head < tail) {
    pthread_mutex_lock(&g_orphan_mu);
    while (head < tail) {
      size_t idx = (size_t)(head & RING_MASK);
      assert(g_orphan_count < MAX_ORPHANS);
      g_orphan_ptr[g_orphan_count] = g_ring_ptr[idx];
      g_orphan_epoch[g_orphan_count] = g_ring_epoch[idx];
      g_orphan_count++;
      atomic_store_explicit(&g_has_orphans, true, memory_order_release);
      head++;
    }
    pthread_mutex_unlock(&g_orphan_mu);
  }
  atomic_store_explicit(&g_ring_head, 0, memory_order_relaxed);
  atomic_store_explicit(&g_ring_tail, 0, memory_order_relaxed);
  g_cached_head = 0;
  pthread_mutex_unlock(&g_reclaim_mu);
  pthread_mutex_unlock(&g_reg_mu);
}

static void* producer_thread(void* arg) {
  (void)arg;
  for (int i = 0; i < 2; ++i) {
    SlotRoot* next = (SlotRoot*)malloc(sizeof(SlotRoot));
    next->value = (i + 2) * 10;
    next->id = i + 1;
    SlotRoot* prev = atomic_load_explicit(&g_hot_root, memory_order_relaxed);
    atomic_store_explicit(&g_hot_root, next, memory_order_seq_cst);
    retire_root(prev);
  }
  producer_exit_flush();
  return NULL;
}

static void* reader_thread(void* arg) {
  (void)arg;
  uint64_t g = atomic_load_explicit(&g_epoch, memory_order_acquire);
  atomic_store_explicit(&g_reader_epoch, g | ACTIVE_BIT, memory_order_seq_cst);
  atomic_thread_fence(memory_order_seq_cst);

  SlotRoot* r = atomic_load_explicit(&g_hot_root, memory_order_acquire);
  int v = r->value;
  assert(v == 10 || v == 20 || v == 30);

  atomic_store_explicit(&g_reader_epoch, 0, memory_order_release);
  return NULL;
}

static void* reclaimer_thread(void* arg) {
  (void)arg;
  if (has_pending_fast()) {
    run_reclaim_passes(3, true);
  }
  return NULL;
}

int main(void) {
  atomic_init(&g_epoch, 3);
  atomic_init(&g_has_orphans, false);
  atomic_init(&g_reader_epoch, 0);
  atomic_init(&g_ring_head, 0);
  atomic_init(&g_ring_tail, 0);
  g_cached_head = 0;
  g_orphan_count = 0;
  for (int i = 0; i < 2; ++i) {
    atomic_init(&g_freed_count[i], 0);
  }

  SlotRoot* r0 = (SlotRoot*)malloc(sizeof(SlotRoot));
  r0->value = 10;
  r0->id = 0;
  atomic_init(&g_hot_root, r0);

  pthread_t t_prod, t_read, t_recl;
  pthread_create(&t_prod, NULL, producer_thread, NULL);
  pthread_create(&t_read, NULL, reader_thread, NULL);
  pthread_create(&t_recl, NULL, reclaimer_thread, NULL);

  pthread_join(t_prod, NULL);
  pthread_join(t_read, NULL);
  pthread_join(t_recl, NULL);

  // Final reclaim after quiescence must drain every retired item (no leak, no double free).
  run_reclaim_passes(3, true);
  for (int i = 0; i < 2; ++i) {
    assert(atomic_load_explicit(&g_freed_count[i], memory_order_relaxed) == 1);
  }

  SlotRoot* live = atomic_load_explicit(&g_hot_root, memory_order_relaxed);
  assert(live->id == 2 && live->value == 30);
  free(live);
  return 0;
}
