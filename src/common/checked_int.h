#pragma once

#include <concepts>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

namespace common {

template <typename T>
concept NonBoolIntegral = std::integral<T> && !std::same_as<T, bool>;

template <typename T>
concept NonBoolUnsigned = std::unsigned_integral<T> && !std::same_as<T, bool>;

template <NonBoolIntegral To, NonBoolIntegral From>
inline To CheckedCast(From value) {
  if (!std::in_range<To>(value)) {
    throw std::overflow_error("integer conversion out of range");
  }
  return static_cast<To>(value);
}

template <NonBoolUnsigned T>
inline T CheckedAdd(T a, T b) {
  if (b > static_cast<T>(std::numeric_limits<T>::max() - a)) {
    throw std::overflow_error("unsigned integer addition overflow");
  }
  return static_cast<T>(a + b);
}

template <NonBoolUnsigned T>
inline T CheckedMul(T a, T b) {
  if (a != 0 && b > static_cast<T>(std::numeric_limits<T>::max() / a)) {
    throw std::overflow_error("unsigned integer multiplication overflow");
  }
  return static_cast<T>(a * b);
}

inline bool TryCheckedAddInt64(std::int64_t left, std::int64_t right, std::int64_t* out) noexcept {
  if ((right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) ||
      (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right)) {
    return false;
  }
  *out = left + right;
  return true;
}

inline bool TryCheckedSubInt64(std::int64_t left, std::int64_t right, std::int64_t* out) noexcept {
  if ((right > 0 && left < std::numeric_limits<std::int64_t>::min() + right) ||
      (right < 0 && left > std::numeric_limits<std::int64_t>::max() + right)) {
    return false;
  }
  *out = left - right;
  return true;
}

}  // namespace common
