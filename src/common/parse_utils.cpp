#include "common/parse_utils.h"

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <exception>
#include <memory>
#include <span>

namespace common {

namespace {
template <typename T>
bool ParseInt(std::string_view text, T* out) noexcept {
  if (text.empty()) return false;
  const char* begin = std::to_address(text.begin());
  const char* end = std::to_address(text.end());
  const auto res = std::from_chars(begin, end, *out);
  return res.ec == std::errc() && res.ptr == end;
}

template <typename T>
bool ParseRedisFloat(std::string_view text, T* out) {
  if (text.empty() || std::isspace(static_cast<unsigned char>(text.front()))) {
    return false;
  }
  if constexpr (requires(const char* p, T& v, std::chars_format f) {
                  std::from_chars(p, p, v, f);
                }) {
    bool negative = false;
    if (text[0] == '+') {
      text.remove_prefix(1);
      if (text.empty() || text[0] == '+' || text[0] == '-') return false;
    } else if (text[0] == '-') {
      negative = true;
      text.remove_prefix(1);
      if (text.empty() || text[0] == '+' || text[0] == '-') return false;
    }
    std::chars_format fmt = std::chars_format::general;
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
      text.remove_prefix(2);
      if (text.empty() || (!std::isxdigit(static_cast<unsigned char>(text[0])) && text[0] != '.')) {
        return false;
      }
      fmt = std::chars_format::hex;
    }
    T value = 0.0;
    const char* begin = std::to_address(text.begin());
    const char* end = std::to_address(text.end());
    const auto res = std::from_chars(begin, end, value, fmt);
    if (res.ec != std::errc{} || res.ptr != end || std::isnan(value)) return false;
    *out = negative ? -value : value;
    return true;
  } else {
    try {
      const std::string str(text);
      std::size_t pos = 0;
      const double value = std::stod(str, &pos);
      if (pos != str.size() || std::isnan(value)) return false;
      *out = static_cast<T>(value);
      return true;
    } catch (const std::exception&) {
      return false;
    }
  }
}

template <typename T>
std::string_view FormatNonIntegerDouble(T value, std::span<char> buf) noexcept {
  // Detect floating-point std::to_chars directly: Apple libc++ provides
  // lock-free float to_chars even when __cpp_lib_to_chars is not defined.
  if constexpr (requires(char* p, T v) {
                  std::to_chars(p, p, v, std::chars_format::general, 17);
                }) {
    const auto res = std::to_chars(std::to_address(buf.begin()), std::to_address(buf.end()), value,
                                   std::chars_format::general, 17);
    if (res.ec == std::errc{}) {
      return std::string_view(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
    }
    return {};
  } else {
    const int n = std::snprintf(buf.data(), buf.size(), "%.17g", value);
    if (n <= 0 || static_cast<std::size_t>(n) >= buf.size()) return {};
    return std::string_view(buf.data(), static_cast<std::size_t>(n));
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

bool ParseRedisDouble(std::string_view text, double* out) { return ParseRedisFloat(text, out); }

std::string_view FormatInt64ToBuffer(std::int64_t value, std::span<char> buf) noexcept {
  const auto res = std::to_chars(std::to_address(buf.begin()), std::to_address(buf.end()), value);
  if (res.ec != std::errc{}) return {};
  return std::string_view(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
}

std::string_view FormatUint64ToBuffer(std::uint64_t value, std::span<char> buf) noexcept {
  const auto res = std::to_chars(std::to_address(buf.begin()), std::to_address(buf.end()), value);
  if (res.ec != std::errc{}) return {};
  return std::string_view(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
}

std::string_view FormatDoubleToBuffer(double value, std::span<char> buf) noexcept {
  if (std::isinf(value)) {
    return value > 0 ? std::string_view("inf", 3) : std::string_view("-inf", 4);
  }
  if (value == 0.0) value = 0.0;
  // Every exact integer in [-2^53, 2^53] has <= 16 decimal digits, so "%.17g" always renders
  // it as plain decimal digits without exponent.
  constexpr double kMaxExactInt = 9007199254740992.0;
  if (value >= -kMaxExactInt && value <= kMaxExactInt && std::trunc(value) == value) {
    return FormatInt64ToBuffer(static_cast<std::int64_t>(value), buf);
  }
  return FormatNonIntegerDouble(value, buf);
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
