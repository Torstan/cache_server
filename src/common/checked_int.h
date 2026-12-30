#pragma once

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>

namespace common {

template <typename To, typename From>
inline To CheckedCast(From value) {
  static_assert(std::is_integral_v<To> && !std::is_same_v<To, bool>,
                "CheckedCast target must be a non-bool integral type");
  static_assert(std::is_integral_v<From> && !std::is_same_v<From, bool>,
                "CheckedCast source must be a non-bool integral type");

  if constexpr (std::is_signed_v<From> == std::is_signed_v<To>) {
    if constexpr (sizeof(To) < sizeof(From)) {
      if constexpr (std::is_signed_v<From>) {
        if (value < std::numeric_limits<To>::min() || value > std::numeric_limits<To>::max()) {
          throw std::overflow_error("integer conversion out of range");
        }
      } else {
        if (value > std::numeric_limits<To>::max()) {
          throw std::overflow_error("integer conversion out of range");
        }
      }
    }
  } else if constexpr (std::is_signed_v<From>) {
    if (value < 0) {
      throw std::overflow_error("negative integer conversion to unsigned");
    }
    if constexpr (sizeof(To) < sizeof(From)) {
      const auto unsigned_val = static_cast<std::make_unsigned_t<From>>(value);
      if (unsigned_val > std::numeric_limits<To>::max()) {
        throw std::overflow_error("integer conversion out of range");
      }
    }
  } else {
    if constexpr (sizeof(To) <= sizeof(From)) {
      const auto max_signed = static_cast<std::make_unsigned_t<To>>(std::numeric_limits<To>::max());
      if (value > max_signed) {
        throw std::overflow_error("integer conversion out of range");
      }
    }
  }
  return static_cast<To>(value);
}

template <typename T>
inline T CheckedAdd(T a, T b) {
  static_assert(std::is_integral_v<T> && std::is_unsigned_v<T> && !std::is_same_v<T, bool>,
                "CheckedAdd requires a non-bool unsigned integral type");
  if (b > static_cast<T>(std::numeric_limits<T>::max() - a)) {
    throw std::overflow_error("unsigned integer addition overflow");
  }
  return static_cast<T>(a + b);
}

template <typename T>
inline T CheckedMul(T a, T b) {
  static_assert(std::is_integral_v<T> && std::is_unsigned_v<T> && !std::is_same_v<T, bool>,
                "CheckedMul requires a non-bool unsigned integral type");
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
