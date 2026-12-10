#include "test_harness.h"

#include "net/adaptive_coalescer.h"

using net::AdaptiveCoalescer;

CACHE_TEST(AdaptiveCoalescerStaysZeroForLowConcurrencyIdleAndBursts) {
  AdaptiveCoalescer c;
  // Fewer than 4 active connections must never coalesce.
  for (int i = 0; i < 6; ++i) {
    test::Require(c.OnTick(3, 1, 1, 10) == 0, "active < 4 stays zero");
  }
  // Idle tick (events == 0) resets streak and stays zero.
  test::Require(c.OnTick(25, 2, 2, 15) == 0, "first active tick warms streak");
  test::Require(c.OnTick(25, 0, 0, 1000) == 0, "idle tick resets streak");
  test::Require(c.OnTick(25, 2, 2, 15) == 0, "post-idle first tick stays zero");
  test::Require(c.OnTick(25, 2, 2, 15) == 0, "post-idle second tick stays zero");
}

CACHE_TEST(AdaptiveCoalescerSkipsOpenLoopLowRateAndPipelinedTraffic) {
  AdaptiveCoalescer c;
  // Simulate B5 40k QPS on 4w (10k/worker => ~100 us per single read).
  for (int i = 0; i < 8; ++i) {
    test::Require(c.OnTick(25, 1, 1, 100) == 0,
                  "open-loop 10k/worker stays zero");
  }
  // Simulate B5 40k QPS on 2w (20k/worker => ~50 us per single read).
  for (int i = 0; i < 8; ++i) {
    test::Require(c.OnTick(50, 1, 1, 50) == 0,
                  "open-loop 20k/worker stays zero");
  }
  // Simulate B2 d64 pipelined reads (64 commands per single read event).
  for (int i = 0; i < 8; ++i) {
    test::Require(c.OnTick(12, 1, 64, 15) == 0,
                  "pipelined traffic stays zero");
  }
}

CACHE_TEST(AdaptiveCoalescerRampsUpHoldsAndBacksOffWithHysteresis) {
  AdaptiveCoalescer c;
  // Two warm-up ticks before engaging.
  test::Require(c.OnTick(25, 2, 2, 20) == 0, "warmup tick 1");
  test::Require(c.OnTick(25, 2, 2, 20) == 0, "warmup tick 2");

  // Small batches (< target_batch / 2 = 8) ramp from kMinCoalesceUs to kMaxCoalesceUs.
  const auto first = c.OnTick(25, 2, 2, 20);
  test::Require(first == AdaptiveCoalescer::kMinCoalesceUs,
                "first engaged tick starts at min coalesce window");
  auto prev = first;
  for (int i = 0; i < 10; ++i) {
    const auto cur = c.OnTick(25, 2, 2, 20);
    test::Require(cur >= prev && cur <= AdaptiveCoalescer::kMaxCoalesceUs,
                  "coalesce window rises monotonically up to max");
    prev = cur;
  }
  test::Require(prev == AdaptiveCoalescer::kMaxCoalesceUs,
                "coalesce window reaches configured max");

  // Deadband [target_batch / 2, target_batch) holds steady.
  test::Require(c.OnTick(25, 10, 10, 100) == AdaptiveCoalescer::kMaxCoalesceUs,
                "mid-sized batch holds window in hysteresis band");

  // Reaching target_batch backs off step-by-step down to 0.
  auto backed = prev;
  for (int i = 0; i < 10 && backed > 0; ++i) {
    const auto cur = c.OnTick(25, 16, 16, 150);
    test::Require(cur < backed, "large batch steps coalesce window down");
    backed = cur;
  }
  test::Require(backed == 0, "sustained large batches back off to zero");

  // Pipeline, low arrival rate, or idle immediately resets engaged window to 0.
  test::Require(c.OnTick(25, 2, 2, 20) == AdaptiveCoalescer::kMinCoalesceUs,
                "re-engages when small batches return while streak is warm");
  test::Require(c.OnTick(25, 2, 2, 100) == 0,
                "low full-period arrival rate unlatches window immediately");
  test::Require(c.OnTick(25, 2, 2, 20) == 0,
                "streak was cleared by low-rate reset");
  test::Require(c.OnTick(25, 2, 2, 20) == 0, "warmup tick 2 after reset");
  test::Require(c.OnTick(25, 2, 2, 20) == AdaptiveCoalescer::kMinCoalesceUs,
                "re-engages after two busy ticks");
  test::Require(c.OnTick(25, 2, 128, 20) == 0,
                "pipelined batch resets window immediately");
  test::Require(c.OnTick(25, 2, 2, 20) == 0,
                "streak was cleared by pipeline reset");
}
