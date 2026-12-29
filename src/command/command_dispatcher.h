#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "cache/cache_engine.h"
#include "protocol/response.h"

namespace command {

class CommandDispatcher {
 public:
  CommandDispatcher() = default;

  protocol::Response Execute(const std::vector<std::string>& args, cache::CacheEngine& engine,
                             std::uint64_t now_us) const;
  protocol::Response Execute(const std::vector<std::string_view>& args, cache::CacheEngine& engine,
                             std::uint64_t now_us) const;
  void ExecuteDirect(const std::vector<std::string_view>& args, cache::CacheEngine& engine,
                     std::uint64_t now_us, std::string* out) const;
  bool IsWriteCommand(std::string_view command) const;
  protocol::Response ExecuteReadOnly(const std::vector<std::string_view>& args,
                                     cache::CacheEngine& engine, std::uint64_t now_us,
                                     const std::function<bool(std::size_t)>& can_read) const;
  void ExecuteReadOnlyDirect(const std::vector<std::string_view>& args, cache::CacheEngine& engine,
                             std::uint64_t now_us, const std::function<bool(std::size_t)>& can_read,
                             std::string* out) const;
};

}  // namespace command
