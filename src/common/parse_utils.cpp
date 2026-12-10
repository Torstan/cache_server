#include "common/parse_utils.h"

#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <locale>
#include <sstream>

namespace common {

bool ParseInt64(std::string_view text, std::int64_t* out) {
  if (text.empty()) return false;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto res = std::from_chars(begin, end, *out);
  return res.ec == std::errc() && res.ptr == end;
}

bool ParseUint64(std::string_view text, std::uint64_t* out) {
  if (text.empty()) return false;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto res = std::from_chars(begin, end, *out);
  return res.ec == std::errc() && res.ptr == end;
}

bool ParseFiniteDouble(std::string_view text, double* out) {
  if (text.empty() || std::isspace(static_cast<unsigned char>(text.front()))) {
    return false;
  }
  std::string str(text);
  char* end = nullptr;
  errno = 0;
  const double value = std::strtod(str.c_str(), &end);
  if (errno == ERANGE || end != str.c_str() + str.size() || !std::isfinite(value)) {
    return false;
  }
  *out = value;
  return true;
}

std::string FormatDouble(double value) {
  if (value == 0.0) value = 0.0;
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::setprecision(17) << value;
  return out.str();
}

std::string ToUpperAscii(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (unsigned char ch : text) {
    result.push_back(ch >= 'a' && ch <= 'z'
                         ? static_cast<char>(ch - 'a' + 'A')
                         : static_cast<char>(ch));
  }
  return result;
}

}  // namespace common
