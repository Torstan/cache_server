#pragma once

#include <cstdint>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

#include "cache/cache_engine.h"
#include "command/command_dispatcher.h"
#include "repl/repl_frame.h"

namespace repl {

// One polling thread applies frames. Client reads hold the same mutex for the
// entire command, so readiness, data and sequence cannot change mid-read.
class SlaveReplicator {
 public:
  enum class SlotState : std::uint8_t { kOffline, kCatchingUp, kOnline };
  explicit SlaveReplicator(cache::CacheEngine* engine);
  bool EnqueueFrame(const Frame& frame);
  protocol::Response ExecuteReadViews(const std::vector<std::string_view>& args,
                                      std::uint64_t now_us, bool reads_enabled);
  void ExecuteReadViewsDirect(const std::vector<std::string_view>& args, std::uint64_t now_us,
                              bool reads_enabled, std::string* out);
  std::string CurrentSessionId() const;
  std::vector<std::pair<std::size_t, std::uint64_t>> Positions() const;

 private:
  friend struct ReplicatorTestAccess;
  struct SlotApplyState {
    SlotState state = SlotState::kOffline;
    std::uint64_t applied_seq = 0;
    bool need_snapshot = false;
  };
  bool ApplyLog(std::size_t slot, const cache::BinlogRecord& record, std::uint64_t now);
  bool ApplyRecord(const cache::BinlogRecord& record, std::uint64_t now, std::size_t slot);
  bool ApplySnapshot(const Frame& frame);

  cache::CacheEngine* engine_;
  command::CommandDispatcher dispatcher_;
  mutable std::shared_mutex mutex_;
  std::vector<SlotApplyState> slots_;
  std::string session_id_;
};
}  // namespace repl
