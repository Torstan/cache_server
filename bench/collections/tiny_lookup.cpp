// Compare two lower-bound algorithms on real compact block layouts.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include "immutable_container/compact_block.h"

namespace {
using namespace immutable_container;
using Clock = std::chrono::steady_clock;
volatile std::size_t hits_observed = 0;

std::string field(int index, int width) {
  char suffix[9];
  std::snprintf(suffix, sizeof(suffix), "%08x", unsigned(index));
  return std::string(width - 8, 'f') + suffix;
}

template <bool Linear, typename Block>
bool contains(const Block& block, std::string_view key) {
  std::size_t first = 0;
  const auto size = block.Size();
  if constexpr (Linear) {
    while (first < size && block.KeyAt(first) < key) ++first;
  } else {
    std::size_t last = size;
    while (first < last) {
      const auto mid = first + (last - first) / 2;
      if (block.KeyAt(mid) < key)
        first = mid + 1;
      else
        last = mid;
    }
  }
  return first < size && !(key < block.KeyAt(first));
}

template <bool Linear, typename Value>
void measure(const char* kind, int count, int width) {
  using Block =
      CompactBlock<PackedString, Value, AtomicRefCount, std::uint16_t>;
  std::vector<std::string> fields;
  for (int i = 0; i <= 2 * count; ++i) fields.push_back(field(i, width));
  const std::string text(width == 8 ? 8 : 64, 'v');
  std::size_t arena = count * width;
  if constexpr (std::is_same_v<Value, PackedString>)
    arena += count * text.size();
  const auto block = Block::Build(
      count, Block::AllocationBytes(count, arena).value(), [&](auto emit) {
        for (int i = 0; i < count; ++i) {
          const std::string_view key = fields[i * 2 + 1];
          if constexpr (std::is_same_v<Value, PackedString>)
            emit({key, text});
          else
            emit({key, Value{}});
        }
      });

  for (std::string_view mix : {"hit", "miss", "mixed"}) {
    std::vector<std::string_view> queries;
    std::uint32_t state = 7;
    for (int i = 0; i < 2048; ++i) {
      state = state * 1664525u + 1013904223u;
      const bool hit = mix == "hit" || (mix == "mixed" && i % 2);
      const auto index =
          (std::uint64_t(state) * (hit ? count : count + 1)) >> 32;
      queries.push_back(fields[2 * index + hit]);
    }
    auto trial = [&] {
      std::size_t hits = 0;
      for (auto query : queries) hits += contains<Linear>(*block, query);
      return hits;
    };
    const auto expected = mix == "hit"    ? queries.size()
                          : mix == "miss" ? 0
                                          : queries.size() / 2;
    if (trial() != expected) throw std::runtime_error("lookup count differs");
    constexpr int passes = 40;
    auto start = Clock::now();
    for (int p = 0; p < passes; ++p) {
      std::atomic_signal_fence(std::memory_order_acq_rel);
      hits_observed += trial();
    }
    auto ns =
        std::chrono::duration<double, std::nano>(Clock::now() - start).count();
    std::printf("%s,%d,%d,%s,%.4f\n", kind, width, count, mix.data(),
                ns / (queries.size() * passes));
  }
}

template <bool Linear>
void run() {
  for (int width : {8, 32})
    for (int n = 1; n <= 8; ++n) {
      measure<Linear, immutable_container::PackedString>("hash", n, width);
      measure<Linear, immutable_container::UnitValue>("set", n, width);
      measure<Linear, double>("zset", n, width);
    }
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  std::puts("kind,key_width,n,queries,ns_per_lookup");
  if (std::string_view(argv[1]) == "linear")
    run<true>();
  else if (std::string_view(argv[1]) == "binary")
    run<false>();
  else
    return 2;
}
