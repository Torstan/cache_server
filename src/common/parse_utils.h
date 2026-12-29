#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace common {

bool ParseInt64(std::string_view text, std::int64_t* out) noexcept;
bool ParseUint64(std::string_view text, std::uint64_t* out) noexcept;
bool ParseRedisDouble(std::string_view text, double* out);
bool ParseFiniteDouble(std::string_view text, double* out);
// Zero-allocation formatting into caller-owned stack buffer (recommended >= 32 B).
std::string_view FormatInt64ToBuffer(std::int64_t value, char* buf, std::size_t cap) noexcept;
std::string_view FormatDoubleToBuffer(double value, char* buf, std::size_t cap) noexcept;
std::string FormatDouble(double value);
std::string ToUpperAscii(std::string_view text);

// Case-insensitive comparison of `text` against an uppercase ASCII literal.
inline bool EqualsIgnoreCaseAscii(std::string_view text, std::string_view upper_literal) noexcept {
  if (text.size() != upper_literal.size()) return false;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const unsigned char ch = static_cast<unsigned char>(text[i]);
    const char up =
        (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : static_cast<char>(ch);
    if (up != upper_literal[i]) return false;
  }
  return true;
}

}  // namespace common
