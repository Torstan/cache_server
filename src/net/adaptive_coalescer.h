#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace net {

// Adaptive hysteresis coalescer for multi-worker macOS event loops.
// Groups small rapid kqueue wakeups under saturation while staying at 0 us
// for low concurrency, idle periods, open-loop low-rate traffic, and pipelines.
class AdaptiveCoalescer {
 public:
  static constexpr std::size_t kMinActiveConnections = 4;
  static constexpr std::uint32_t kMaxTargetBatch = 16;
  static constexpr std::uint32_t kMinCoalesceUs = 25;
  static constexpr std::uint32_t kMaxCoalesceUs = 75;
  static constexpr std::uint32_t kStepUs = 25;
  static constexpr std::uint64_t kBusyUsPerEvent = 22;

  void Reset() noexcept {
    active_streak_ = 0;
    coalesce_us_ = 0;
  }

  // `tick_elapsed_us` is the full tick-to-tick period (including any prior
  // coalesce sleep) so low-rate open-loop traffic cannot self-latch.
  std::uint32_t OnTick(std::size_t active_connections, std::uint32_t io_events,
                       std::uint32_t commands,
                       std::uint64_t tick_elapsed_us) noexcept {
    if (active_connections < kMinActiveConnections || io_events == 0) {
      Reset();
      return 0;
    }
    const std::uint64_t events_u64 = static_cast<std::uint64_t>(io_events);
    if (static_cast<std::uint64_t>(commands) > events_u64 * 2 ||
        tick_elapsed_us > events_u64 * kBusyUsPerEvent) {
      Reset();
      return 0;
    }
    if (active_streak_ < 2) {
      ++active_streak_;
      return 0;
    }
    const std::uint32_t target_batch = static_cast<std::uint32_t>(
        std::min<std::size_t>(active_connections, kMaxTargetBatch));
    if (io_events >= target_batch) {
      coalesce_us_ = coalesce_us_ > kStepUs ? coalesce_us_ - kStepUs : 0;
    } else if (io_events * 2 < target_batch) {
      if (coalesce_us_ < kMinCoalesceUs) {
        coalesce_us_ = kMinCoalesceUs;
      } else if (coalesce_us_ < kMaxCoalesceUs) {
        coalesce_us_ = std::min(kMaxCoalesceUs, coalesce_us_ + kStepUs);
      }
    }
    return coalesce_us_;
  }

 private:
  std::uint32_t active_streak_ = 0;
  std::uint32_t coalesce_us_ = 0;
};

}  // namespace net
