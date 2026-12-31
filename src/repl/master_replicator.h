#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "cache/cache_engine.h"
#include "common/safety_annotations.h"
#include "repl/repl_frame.h"

namespace repl {

struct ReplicaSlotState {
  std::uint64_t acked_seq = 0;
  std::uint64_t sent_seq = 0;
  bool need_snapshot = false;

  // Discards unacknowledged progress; the slot resumes from a snapshot.
  void RequireSnapshot() noexcept {
    need_snapshot = true;
    sent_seq = acked_seq;
  }
};

struct ReplicaSession {
  std::string replica_id;
  std::string session_id;
  std::vector<ReplicaSlotState> slots;
  std::size_t next_slot = 0;
  bool reset = false;
};

class MasterReplicator {
 public:
  explicit MasterReplicator(cache::CacheEngine* engine);
  // Owns session mutation and batch construction; callers send after return.
  std::vector<Frame> Poll(const Frame& hello, std::size_t max_frames);
  void Maintain();
  void SetGlobalBinlogBudget(std::size_t bytes);

 private:
  ReplicaSession* OnHelloUnlocked(const Frame& hello) CACHE_REQUIRES(mutex_);
  void BuildFrames(ReplicaSession& replica, std::size_t max_frames, std::vector<Frame>* frames,
                   std::vector<std::pair<std::size_t, std::uint64_t>>* completed)
      CACHE_REQUIRES(mutex_);
  ReplicaSession* FindReplica(const std::string& replica_id) CACHE_REQUIRES(mutex_);
  std::string NewSessionId(const std::string& replica_id) CACHE_REQUIRES(mutex_);
  Frame BuildSnapshotFrame(const ReplicaSession& replica, std::size_t slot_id) const;
  void CollectGarbage() CACHE_REQUIRES(mutex_);
  void EnforceBudget() CACHE_REQUIRES(mutex_);

  cache::CacheEngine* engine_;
  mutable common::Mutex mutex_;
  std::string epoch_;
  std::vector<ReplicaSession> replicas_ CACHE_GUARDED_BY(mutex_);
  std::uint64_t next_session_seq_ CACHE_GUARDED_BY(mutex_) = 1;
  std::size_t global_binlog_budget_bytes_ CACHE_GUARDED_BY(mutex_) =
      std::numeric_limits<std::size_t>::max();
  bool binlog_enabled_ CACHE_GUARDED_BY(mutex_) = true;
};

}  // namespace repl
