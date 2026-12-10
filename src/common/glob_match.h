#pragma once

#include <string_view>

namespace common {

bool GlobMatch(std::string_view pattern, std::string_view value);

}  // namespace common
