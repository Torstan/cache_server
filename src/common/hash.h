#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace common {

static constexpr std::size_t kSlotCount = 100003;

#if defined(__clang__)
#define CACHE_ALLOW_UNSIGNED_WRAP __attribute__((no_sanitize("unsigned-integer-overflow")))
#else
#define CACHE_ALLOW_UNSIGNED_WRAP
#endif

CACHE_ALLOW_UNSIGNED_WRAP inline std::uint64_t Fnva64(std::string_view value) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (char raw : value) {
    const unsigned char ch = static_cast<unsigned char>(raw);
    hash ^= ch;
    hash *= 1099511628211ULL;
  }
  return hash;
}

#undef CACHE_ALLOW_UNSIGNED_WRAP

inline std::size_t SlotForKey(std::string_view key) {
  return static_cast<std::size_t>(Fnva64(key) % kSlotCount);
}

}  // namespace common
