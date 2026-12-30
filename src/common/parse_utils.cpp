#include "common/parse_utils.h"

#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <utility>

namespace common {

namespace {
template <typename T>
bool ParseInt(std::string_view text, T* out) noexcept {
  if (text.empty()) return false;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto res = std::from_chars(begin, end, *out);
  return res.ec == std::errc() && res.ptr == end;
}

bool ParseDoubleNullTerminated(const char* cstr, std::size_t len, double* out) noexcept {
  char* end = nullptr;
  errno = 0;
  const double value = std::strtod(cstr, &end);
  if (end != cstr + len || std::isnan(value)) {
    return false;
  }
  if (errno == ERANGE && (std::isinf(value) || value == 0.0)) {
    return false;
  }
  *out = value;
  return true;
}

// Detect floating-point std::to_chars directly via SFINAE: Apple libc++ implements
// lock-free float to_chars in C++17 without defining __cpp_lib_to_chars.
template <typename T, typename = void>
struct HasFloatToChars : std::false_type {};

template <typename T>
struct HasFloatToChars<T, std::void_t<decltype(std::to_chars(
                              std::declval<char*>(), std::declval<char*>(), std::declval<T>(),
                              std::declval<std::chars_format>(), std::declval<int>()))>>
    : std::true_type {};

template <typename T>
std::string_view FormatNonIntegerDouble(T value, char* buf, std::size_t cap) noexcept {
  if constexpr (HasFloatToChars<T>::value) {
    const auto res = std::to_chars(buf, buf + cap, value, std::chars_format::general, 17);
    if (res.ec == std::errc{}) {
      return std::string_view(buf, static_cast<std::size_t>(res.ptr - buf));
    }
    return {};
  } else {
    const int n = std::snprintf(buf, cap, "%.17g", value);
    if (n <= 0 || static_cast<std::size_t>(n) >= cap) return {};
    return std::string_view(buf, static_cast<std::size_t>(n));
  }
}
}  // namespace

bool ParseInt64(std::string_view text, std::int64_t* out) noexcept {
  if (text.empty()) return false;
  if (text[0] == '0' && text.size() > 1) return false;
  if (text[0] == '-' && (text.size() < 2 || text[1] == '0')) return false;
  return ParseInt(text, out);
}

bool ParseUint64(std::string_view text, std::uint64_t* out) noexcept { return ParseInt(text, out); }

bool ParseRedisDouble(std::string_view text, double* out) {
  if (text.empty() || std::isspace(static_cast<unsigned char>(text.front()))) {
    return false;
  }
  if (text.size() < 64) {
    char stack_buf[64];
    std::memcpy(stack_buf, text.data(), text.size());
    stack_buf[text.size()] = '\0';
    return ParseDoubleNullTerminated(stack_buf, text.size(), out);
  }
  std::string str(text);
  return ParseDoubleNullTerminated(str.c_str(), str.size(), out);
}

std::string_view FormatInt64ToBuffer(std::int64_t value, char* buf, std::size_t cap) noexcept {
  const auto res = std::to_chars(buf, buf + cap, value);
  if (res.ec != std::errc{}) return {};
  return std::string_view(buf, static_cast<std::size_t>(res.ptr - buf));
}

std::string_view FormatUint64ToBuffer(std::uint64_t value, char* buf, std::size_t cap) noexcept {
  const auto res = std::to_chars(buf, buf + cap, value);
  if (res.ec != std::errc{}) return {};
  return std::string_view(buf, static_cast<std::size_t>(res.ptr - buf));
}

std::string_view FormatDoubleToBuffer(double value, char* buf, std::size_t cap) noexcept {
  if (std::isinf(value)) {
    return value > 0 ? std::string_view("inf", 3) : std::string_view("-inf", 4);
  }
  if (value == 0.0) value = 0.0;
  // Every exact integer in [-2^53, 2^53] has <= 16 decimal digits, so "%.17g" always renders
  // it as plain decimal digits without exponent.
  constexpr double kMaxExactInt = 9007199254740992.0;
  if (value >= -kMaxExactInt && value <= kMaxExactInt && std::trunc(value) == value) {
    return FormatInt64ToBuffer(static_cast<std::int64_t>(value), buf, cap);
  }
  return FormatNonIntegerDouble(value, buf, cap);
}

std::string ToUpperAscii(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (char raw : text) {
    const unsigned char ch = static_cast<unsigned char>(raw);
    result.push_back(ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A')
                                            : static_cast<char>(ch));
  }
  return result;
}

}  // namespace common
