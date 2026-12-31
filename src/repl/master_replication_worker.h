#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <thread>
#include <vector>

#include "common/safety_annotations.h"
#include "conn_util/fd_notifier.h"
#include "repl/master_replicator.h"
#include "repl/repl_frame.h"

namespace repl {

// Dedicated off-worker multiplexed replication sender so MasterReplicator::Poll()
// and multi-megabyte snapshot transmission never stall business workers, and a
// stalled slow replica never head-of-line blocks healthy replicas.
class MasterReplicationWorker {
 public:
  struct Options {
    std::size_t max_pending_requests = 64;
    std::size_t max_active_streams = 32;
    std::size_t max_poll_frames = 4096;
    std::size_t write_slice_bytes = std::size_t{256} * 1024;
    int write_poll_timeout_ms = 200;
    std::chrono::milliseconds write_stall_timeout = std::chrono::seconds(10);
  };

  explicit MasterReplicationWorker(MasterReplicator* master_replicator);
  MasterReplicationWorker(MasterReplicator* master_replicator, Options options);
  ~MasterReplicationWorker();

  MasterReplicationWorker(const MasterReplicationWorker&) = delete;
  MasterReplicationWorker& operator=(const MasterReplicationWorker&) = delete;
  MasterReplicationWorker(MasterReplicationWorker&&) = delete;
  MasterReplicationWorker& operator=(MasterReplicationWorker&&) = delete;

  bool Valid() const noexcept { return notifier_.valid(); }
  void Start();
  void Stop();

  // Takes ownership of non-blocking `fd` (caller must detach any event-loop
  // watcher first). Always closes `fd` on completion, error, rejection, or Stop().
  void Enqueue(int fd, Frame hello, std::string pending_out);

 private:
  struct Request {
    int fd = -1;
    Frame hello;
    std::string pending_out;
  };

  struct ActiveStream {
    int fd = -1;
    std::vector<Frame> frames;
    std::size_t frame_idx = 0;
    std::string cur_buf;
    std::size_t cur_off = 0;
    std::chrono::steady_clock::time_point last_progress_at{};
  };

  enum class FlushStatus : std::uint8_t { kPending, kDone, kError };

  FlushStatus FlushStream(ActiveStream* stream,
                          std::chrono::steady_clock::time_point now) const noexcept;
  static void CloseAndRemoveStream(std::vector<ActiveStream>* active, std::size_t idx) noexcept;
  void Run();

  MasterReplicator* master_replicator_;
  Options options_;
  conn_util::FdNotifier notifier_;
  common::Mutex mutex_;
  std::deque<Request> queue_ CACHE_GUARDED_BY(mutex_);
  bool stopping_ CACHE_GUARDED_BY(mutex_) = false;
  std::atomic<bool> stop_flag_{false};
  std::thread thread_;
};

}  // namespace repl
