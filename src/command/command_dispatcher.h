#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "cache/cache_engine.h"

namespace command {

class CommandDispatcher {
 public:
  CommandDispatcher() = default;

  void Execute(const std::vector<std::string_view>& args, cache::CacheEngine& engine,
               std::uint64_t now_us, std::string* out) const;
  bool IsWriteCommand(std::string_view command) const;
  void ExecuteReadOnly(const std::vector<std::string_view>& args, cache::CacheEngine& engine,
                       std::uint64_t now_us, const std::function<bool(std::size_t)>& can_read,
                       std::string* out) const;
};

}  // namespace command
