#include "repl/master_replication_worker.h"

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <exception>
#include <utility>

namespace repl {
namespace {

void SuppressSigPipe(int fd) noexcept {
#if defined(SO_NOSIGPIPE)
  int one = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
  (void)fd;
#endif
}

ssize_t WriteNonBlocking(int fd, const char* data, std::size_t len) noexcept {
#if defined(MSG_NOSIGNAL)
  return ::send(fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT);
#else
  return ::write(fd, data, len);
#endif
}

MasterReplicationWorker::Options NormalizeOptions(MasterReplicationWorker::Options options) {
  options.max_pending_requests = std::max<std::size_t>(1, options.max_pending_requests);
  options.max_active_streams = std::max<std::size_t>(1, options.max_active_streams);
  options.max_poll_frames = std::max<std::size_t>(1, options.max_poll_frames);
  options.write_slice_bytes = std::max<std::size_t>(1, options.write_slice_bytes);
  options.write_poll_timeout_ms = std::max(1, options.write_poll_timeout_ms);
  if (options.write_stall_timeout <= std::chrono::milliseconds(0)) {
    options.write_stall_timeout = std::chrono::milliseconds(1);
  }
  return options;
}

}  // namespace

MasterReplicationWorker::MasterReplicationWorker(MasterReplicator* master_replicator)
    : MasterReplicationWorker(master_replicator, Options{}) {}

MasterReplicationWorker::MasterReplicationWorker(MasterReplicator* master_replicator,
                                                 Options options)
    : master_replicator_(master_replicator), options_(NormalizeOptions(options)) {}

MasterReplicationWorker::~MasterReplicationWorker() { Stop(); }

void MasterReplicationWorker::Start() {
  if (!notifier_.valid() || thread_.joinable() || stop_flag_.load(std::memory_order_acquire)) {
    return;
  }
  thread_ = std::thread([this]() { Run(); });
}

void MasterReplicationWorker::Stop() {
  std::deque<Request> drained;
  {
    common::MutexLock lock(mutex_);
    if (stopping_ && !thread_.joinable()) return;
    stopping_ = true;
    stop_flag_.store(true, std::memory_order_release);
    drained.swap(queue_);
  }
  for (const Request& req : drained) {
    if (req.fd >= 0) ::close(req.fd);
  }
  if (notifier_.valid()) (void)notifier_.notify();
  if (thread_.joinable()) thread_.join();
}

void MasterReplicationWorker::Enqueue(int fd, Frame hello, std::string pending_out) {
  if (fd < 0) return;
  SuppressSigPipe(fd);
  {
    common::MutexLock lock(mutex_);
    if (stopping_ || !notifier_.valid() || queue_.size() >= options_.max_pending_requests) {
      ::close(fd);
      return;
    }
    try {
      queue_.push_back(Request{fd, std::move(hello), std::move(pending_out)});
    } catch (...) {
      ::close(fd);
      throw;
    }
  }
  (void)notifier_.notify();
}

MasterReplicationWorker::FlushStatus MasterReplicationWorker::FlushStream(
    ActiveStream* stream, std::chrono::steady_clock::time_point now) const noexcept {
  std::size_t slice_written = 0;
  while (slice_written < options_.write_slice_bytes) {
    while (stream->cur_off >= stream->cur_buf.size()) {
      if (stream->frame_idx >= stream->frames.size()) return FlushStatus::kDone;
      try {
        stream->cur_buf = EncodeFrame(stream->frames[stream->frame_idx]);
        stream->frames[stream->frame_idx] = {};
        ++stream->frame_idx;
        stream->cur_off = 0;
      } catch (const std::exception& ex) {
        std::fprintf(stderr, "replication frame encode failed: %s\n", ex.what());
        return FlushStatus::kError;
      }
    }
    const std::size_t remain = stream->cur_buf.size() - stream->cur_off;
    const std::size_t chunk = std::min(remain, options_.write_slice_bytes - slice_written);
    const ssize_t ret =
        WriteNonBlocking(stream->fd, stream->cur_buf.data() + stream->cur_off, chunk);
    if (ret > 0) {
      const auto n = static_cast<std::size_t>(ret);
      stream->cur_off += n;
      slice_written += n;
      stream->last_progress_at = now;
      continue;
    }
    if (ret < 0 && errno == EINTR) continue;
    if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return FlushStatus::kPending;
    return FlushStatus::kError;
  }
  if (stream->cur_off >= stream->cur_buf.size() && stream->frame_idx >= stream->frames.size()) {
    return FlushStatus::kDone;
  }
  return FlushStatus::kPending;
}

void MasterReplicationWorker::CloseAndRemoveStream(std::vector<ActiveStream>* active,
                                                   std::size_t idx) noexcept {
  if ((*active)[idx].fd >= 0) ::close((*active)[idx].fd);
  if (idx + 1 < active->size()) {
    (*active)[idx] = std::move(active->back());
  }
  active->pop_back();
}

void MasterReplicationWorker::Run() {
  std::vector<ActiveStream> active;
  active.reserve(options_.max_active_streams);
  std::vector<pollfd> pollfds;
  pollfds.reserve(options_.max_active_streams + 1);
  std::deque<Request> batch;
  const int poll_timeout_ms = static_cast<int>(
      std::min<std::int64_t>(options_.write_poll_timeout_ms, options_.write_stall_timeout.count()));

  for (;;) {
    // Drain notifier before inspecting queue_ so no Enqueue/Stop notification is lost.
    (void)notifier_.drain();

    bool should_stop = false;
    {
      common::MutexLock lock(mutex_);
      should_stop = stopping_;
      while (!should_stop && !queue_.empty() &&
             active.size() + batch.size() < options_.max_active_streams) {
        batch.push_back(std::move(queue_.front()));
        queue_.pop_front();
      }
    }
    if (should_stop || stop_flag_.load(std::memory_order_acquire)) break;

    while (!batch.empty()) {
      Request req = std::move(batch.front());
      batch.pop_front();
      if (master_replicator_ == nullptr || stop_flag_.load(std::memory_order_acquire)) {
        ::close(req.fd);
        continue;
      }
      try {
        ActiveStream stream;
        stream.fd = req.fd;
        stream.frames = master_replicator_->Poll(req.hello, options_.max_poll_frames);
        stream.cur_buf = std::move(req.pending_out);
        const auto stream_now = std::chrono::steady_clock::now();
        stream.last_progress_at = stream_now;
        if (FlushStream(&stream, stream_now) == FlushStatus::kPending) {
          active.push_back(std::move(stream));
        } else {
          ::close(stream.fd);
        }
      } catch (const std::exception& ex) {
        std::fprintf(stderr, "replication worker request failed: %s\n", ex.what());
        ::close(req.fd);
      }
    }

    if (active.empty()) {
      bool idle = false;
      {
        common::MutexLock lock(mutex_);
        if (stopping_) break;
        idle = queue_.empty();
      }
      if (!idle) continue;
      pollfd notify_pfd{notifier_.readFd(), POLLIN, 0};
      const int prc = ::poll(&notify_pfd, 1, -1);
      if (prc < 0 && errno != EINTR) break;
      continue;
    }

    pollfds.clear();
    pollfds.push_back(pollfd{notifier_.readFd(), POLLIN, 0});
    for (const ActiveStream& stream : active) {
      pollfds.push_back(pollfd{stream.fd, POLLOUT, 0});
    }

    const int prc = ::poll(pollfds.data(), static_cast<nfds_t>(pollfds.size()), poll_timeout_ms);
    if (prc < 0 && errno == EINTR) continue;
    if (prc < 0 || stop_flag_.load(std::memory_order_acquire)) break;

    const auto after_poll = std::chrono::steady_clock::now();
    for (std::size_t i = active.size(); i > 0; --i) {
      const std::size_t idx = i - 1;
      const unsigned short revents = static_cast<unsigned short>(pollfds[idx + 1].revents);
      const bool fatal = (revents & static_cast<unsigned short>(POLLERR | POLLHUP | POLLNVAL)) != 0;
      if (fatal) {
        CloseAndRemoveStream(&active, idx);
        continue;
      }
      if ((revents & static_cast<unsigned short>(POLLOUT)) != 0) {
        if (FlushStream(&active[idx], after_poll) != FlushStatus::kPending) {
          CloseAndRemoveStream(&active, idx);
          continue;
        }
      }
      if (after_poll - active[idx].last_progress_at >= options_.write_stall_timeout) {
        CloseAndRemoveStream(&active, idx);
      }
    }
  }

  for (const Request& req : batch) {
    if (req.fd >= 0) ::close(req.fd);
  }
  for (const ActiveStream& stream : active) {
    if (stream.fd >= 0) ::close(stream.fd);
  }
}

}  // namespace repl
