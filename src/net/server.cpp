#include "net/server.h"

#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <exception>
#if defined(__APPLE__)
#include <pthread/qos.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif
#include <memory>
#include <span>
#include <stack>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "co_routine.h"
#include "command/command_util.h"
#include "common/parse_utils.h"
#include "common/safety_annotations.h"
#include "common/time.h"
#include "conn_util/endpoint.h"
#include "conn_util/fd_notifier.h"
#include "conn_util/socket_utils.h"
#include "protocol/resp_codec.h"
#include "repl/master_replicator.h"
#include "repl/repl_frame.h"
#include "repl/slave_replicator.h"

namespace net {
namespace {

using co::co_create;
using co::co_eventloop;
using co::co_free;
using co::co_poll;
using co::co_resume;
using co::co_yield_ct;
using co::Coroutine;
using co::FdWatcher;

constexpr std::size_t kPendingFdLimit = 4096;
constexpr std::size_t kPendingReplLimit = 64;
constexpr std::size_t kClientMaxArrayElements = 1024;
constexpr std::size_t kReplicationMaxArrayElements = 1'000'000;
constexpr std::size_t kMaxRetainedOutBufferBytes = std::size_t{64} * 1024;
constexpr std::size_t kMaxRetainedArgsCapacity = 256;
constexpr std::size_t kReadChunkBytes = std::size_t{32} * 1024;
constexpr std::size_t kMaxFastGetBatch = 64;
constexpr int kWritePollMaxTimeouts = 30;
constexpr int kReplWritePollTimeoutMs = 200;
constexpr std::size_t kMaxActiveReplStreams = 32;
constexpr std::size_t kReplWriteSliceBytes = std::size_t{256} * 1024;
constexpr auto kReplWriteStallTimeout = std::chrono::seconds(10);

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr std::size_t kWorkerCoroutineStackBytes = std::size_t{256} * 1024;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr std::size_t kWorkerCoroutineStackBytes = std::size_t{256} * 1024;
#else
constexpr std::size_t kWorkerCoroutineStackBytes = std::size_t{64} * 1024;
#endif
#else
constexpr std::size_t kWorkerCoroutineStackBytes = std::size_t{64} * 1024;
#endif

template <typename Fn>
Fn ResolveSys(const char* name, Fn fallback) {
#if defined(RTLD_NEXT)
  auto resolved = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, name));
  return resolved ? resolved : fallback;
#else
  (void)name;
  return fallback;
#endif
}

ssize_t RawRead(int fd, void* buf, std::size_t len) {
  static const auto fn = ResolveSys("read", &::read);
  return fn(fd, buf, len);
}

ssize_t RawWrite(int fd, const void* buf, std::size_t len) {
  static const auto fn = ResolveSys("write", &::write);
  return fn(fd, buf, len);
}

void ApplyWorkerThreadHints(int worker_id, bool pin_cores) noexcept {
#if defined(__APPLE__)
  (void)worker_id;
  (void)pin_cores;
  (void)::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__linux__)
  if (pin_cores) {
    const unsigned hw = std::thread::hardware_concurrency();
    if (hw > 0) {
      cpu_set_t set;
      CPU_ZERO(&set);
      CPU_SET(static_cast<unsigned>(worker_id) % hw, &set);
      (void)::pthread_setaffinity_np(::pthread_self(), sizeof(set), &set);
    }
  }
#else
  (void)worker_id;
  (void)pin_cores;
#endif
}

bool IsCacheReplCommand(std::span<const std::string_view> args) {
  return !args.empty() && common::EqualsIgnoreCaseAscii(args[0], "CACHE.REPL");
}

bool AcceptMasterCommand(std::string_view name, std::size_t count) {
  return count <= kClientMaxArrayElements || common::EqualsIgnoreCaseAscii(name, "CACHE.REPL");
}

template <typename WaitWritableFn>
bool WriteAllWith(int fd, std::string_view bytes, WaitWritableFn&& wait_writable,
                  int max_timeouts = kWritePollMaxTimeouts) {
  std::size_t written = 0;
  int timeouts = 0;
  while (written < bytes.size()) {
    const ssize_t ret = RawWrite(fd, bytes.data() + written, bytes.size() - written);
    if (ret > 0) {
      written += static_cast<std::size_t>(ret);
      timeouts = 0;
      continue;
    }
    if (ret < 0 && errno == EINTR) continue;
    if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      short revents = 0;
      const int prc = wait_writable(&revents);
      if (prc < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (prc == 0) {
        if (++timeouts >= max_timeouts) return false;
        continue;
      }
      if (revents != 0) return false;
      continue;
    }
    return false;
  }
  return true;
}

// Dedicated off-worker multiplexed replication handler so MasterReplicator::Poll()
// and multi-megabyte snapshot transmission never stall business workers, and a
// stalled slow replica never head-of-line blocks healthy replicas.
class ReplicationWorker {
 public:
  explicit ReplicationWorker(repl::MasterReplicator* master_replicator)
      : master_replicator_(master_replicator) {}
  ~ReplicationWorker() { Stop(); }

  ReplicationWorker(const ReplicationWorker&) = delete;
  ReplicationWorker& operator=(const ReplicationWorker&) = delete;

  bool Valid() const { return notifier_.valid(); }

  void Start() {
    if (!notifier_.valid()) return;
    thread_ = std::thread([this]() { Run(); });
  }

  void Stop() {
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

  void Enqueue(int fd, repl::Frame hello, std::string pending_out) {
    {
      common::MutexLock lock(mutex_);
      if (stopping_ || !notifier_.valid() || queue_.size() >= kPendingReplLimit) {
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

 private:
  struct Request {
    int fd = -1;
    repl::Frame hello;
    std::string pending_out;
  };

  struct ActiveStream {
    int fd = -1;
    std::vector<repl::Frame> frames;
    std::size_t frame_idx = 0;
    std::string cur_buf;
    std::size_t cur_off = 0;
    std::chrono::steady_clock::time_point last_progress_at{};
  };

  enum class FlushStatus : std::uint8_t { kPending, kDone, kError };

  // Write up to kReplWriteSliceBytes non-blockingly so multiple replicas interleave fairly.
  static FlushStatus FlushStream(ActiveStream* stream,
                                 std::chrono::steady_clock::time_point now) noexcept {
    std::size_t slice_written = 0;
    while (slice_written < kReplWriteSliceBytes) {
      while (stream->cur_off >= stream->cur_buf.size()) {
        if (stream->frame_idx >= stream->frames.size()) return FlushStatus::kDone;
        try {
          stream->cur_buf = repl::EncodeFrame(stream->frames[stream->frame_idx]);
          stream->frames[stream->frame_idx] = {};
          ++stream->frame_idx;
          stream->cur_off = 0;
        } catch (const std::exception& ex) {
          fprintf(stderr, "replication frame encode failed: %s\n", ex.what());
          return FlushStatus::kError;
        }
      }
      const std::size_t remain = stream->cur_buf.size() - stream->cur_off;
      const std::size_t chunk = std::min(remain, kReplWriteSliceBytes - slice_written);
      const ssize_t ret = RawWrite(stream->fd, stream->cur_buf.data() + stream->cur_off, chunk);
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

  void CloseAndRemoveStream(std::vector<ActiveStream>* active, std::size_t idx) noexcept {
    if ((*active)[idx].fd >= 0) ::close((*active)[idx].fd);
    if (idx + 1 < active->size()) {
      (*active)[idx] = std::move(active->back());
    }
    active->pop_back();
  }

  void Run() {
    std::vector<ActiveStream> active;
    active.reserve(kMaxActiveReplStreams);
    std::vector<pollfd> pollfds;
    pollfds.reserve(kMaxActiveReplStreams + 1);
    std::deque<Request> batch;

    for (;;) {
      // Drain notifier before inspecting queue_ so no Enqueue/Stop notification is lost.
      (void)notifier_.drain();

      bool should_stop = false;
      {
        common::MutexLock lock(mutex_);
        should_stop = stopping_;
        while (!should_stop && !queue_.empty() &&
               active.size() + batch.size() < kMaxActiveReplStreams) {
          batch.push_back(std::move(queue_.front()));
          queue_.pop_front();
        }
      }
      if (should_stop || stop_flag_.load(std::memory_order_acquire)) break;

      const auto now = std::chrono::steady_clock::now();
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
          stream.frames = master_replicator_->Poll(req.hello, 4096);
          stream.cur_buf = std::move(req.pending_out);
          stream.last_progress_at = now;
          if (FlushStream(&stream, now) == FlushStatus::kPending) {
            active.push_back(std::move(stream));
          } else {
            ::close(stream.fd);
          }
        } catch (const std::exception& ex) {
          fprintf(stderr, "replication worker request failed: %s\n", ex.what());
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

      const int prc =
          ::poll(pollfds.data(), static_cast<nfds_t>(pollfds.size()), kReplWritePollTimeoutMs);
      if (prc < 0 && errno == EINTR) continue;
      if (prc < 0 || stop_flag_.load(std::memory_order_acquire)) break;

      const auto after_poll = std::chrono::steady_clock::now();
      for (std::size_t i = active.size(); i > 0; --i) {
        const std::size_t idx = i - 1;
        const unsigned short revents = static_cast<unsigned short>(pollfds[idx + 1].revents);
        const bool fatal =
            (revents & static_cast<unsigned short>(POLLERR | POLLHUP | POLLNVAL)) != 0;
        if (fatal) {
          CloseAndRemoveStream(&active, idx);
          continue;
        }
        if ((revents & static_cast<unsigned short>(POLLOUT)) != 0) {
          if (FlushStream(&active[idx], after_poll) != FlushStatus::kPending) {
            CloseAndRemoveStream(&active, idx);
          }
        } else if (after_poll - active[idx].last_progress_at >= kReplWriteStallTimeout) {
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

  repl::MasterReplicator* master_replicator_;
  conn_util::FdNotifier notifier_;
  common::Mutex mutex_;
  std::deque<Request> queue_ CACHE_GUARDED_BY(mutex_);
  bool stopping_ CACHE_GUARDED_BY(mutex_) = false;
  std::atomic<bool> stop_flag_{false};
  std::thread thread_;
};

struct Task {
  Coroutine* coroutine = nullptr;
  FdWatcher* active_watcher = nullptr;
  int fd = -1;
  bool ended = false;
};

struct ActiveWatcherScope {
  Task* task;
  ActiveWatcherScope(Task* t, FdWatcher* w) noexcept : task(t) { task->active_watcher = w; }
  ~ActiveWatcherScope() noexcept { task->active_watcher = nullptr; }
};

class Worker {
 public:
  Worker(int worker_id, const ServerConfig* config, cache::CacheEngine* engine,
         const command::CommandDispatcher* dispatcher, repl::SlaveReplicator* slave_replicator,
         ReplicationWorker* repl_worker)
      : worker_id_(worker_id),
        config_(config),
        engine_(engine),
        dispatcher_(dispatcher),
        slave_replicator_(slave_replicator),
        repl_worker_(repl_worker) {}

  ~Worker() {
    RequestStop();
    Join();
  }

  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;

  bool Valid() const { return fd_notifier_.valid(); }

  void Start(int coroutine_count) {
    thread_ = std::thread([this, coroutine_count]() { Run(coroutine_count); });
  }

  void RequestStop() noexcept {
    stopping_.store(true, std::memory_order_release);
    (void)fd_notifier_.notify();
  }

  void Join() {
    if (thread_.joinable()) thread_.join();
    DrainAndClosePendingFds();
  }

  void DispatchFd(int fd) {
    {
      common::MutexLock lock(mutex_);
      if (stopping_.load(std::memory_order_acquire) || pending_fds_.size() >= kPendingFdLimit) {
        ::close(fd);
        return;
      }
      try {
        pending_fds_.push_back(fd);
      } catch (...) {
        ::close(fd);
        throw;
      }
      has_pending_fds_.store(true, std::memory_order_release);
    }
    (void)fd_notifier_.notify();
  }

  void Run(int coroutine_count) {
    if (!fd_notifier_.valid() || !co::ThreadEnv::Init()) return;
    ApplyWorkerThreadHints(worker_id_, config_ != nullptr && config_->pin_cores);
    max_coroutines_ = static_cast<std::size_t>(std::max(1, coroutine_count));
    created_coroutines_ = 0;

    co::CoroutinePoolOptions pool_opts;
    pool_opts.stack_size = kWorkerCoroutineStackBytes;
    pool_opts.max_cached = std::min<std::size_t>(max_coroutines_, 64);
    pool_opts.prewarm_count = std::min<std::size_t>(max_coroutines_, 32);
    (void)co::ThreadEnv::ConfigureCoroutinePool(pool_opts);

    co::EventLoopOptions loop_opts;
    loop_opts.idle_wait_ms = 1;
    loop_opts.busy_poll_us = config_ != nullptr ? std::max(0, config_->busy_poll_us) : 0;
    (void)co::ThreadEnv::SetEventLoopOptions(loop_opts);

    Coroutine* reap_coroutine = co_create([this]() { ReapFdsRoutine(); });
    if (reap_coroutine != nullptr) {
      co_resume(reap_coroutine);
      co_eventloop(&WorkerStopTick, this);
      if (reap_ended_) co_free(reap_coroutine);
    }

    for (auto& task : owned_tasks_) {
      if (task->coroutine != nullptr && task->ended) co_free(task->coroutine);
    }
    owned_tasks_.clear();
    DrainAndClosePendingFds();
  }

 private:
  static int WorkerStopTick(void* arg) { return static_cast<Worker*>(arg)->OnEventLoopTick(); }

  int OnEventLoopTick() {
    if (!stopping_.load(std::memory_order_acquire)) return 0;
    if (!reap_ended_ && reap_watcher_ != nullptr) reap_watcher_->cancel();
    while (!idle_tasks_.empty()) {
      Task* task = idle_tasks_.top();
      idle_tasks_.pop();
      if (!task->ended) co_resume(task->coroutine);
    }
    bool all_ended = reap_ended_;
    for (auto& task : owned_tasks_) {
      if (!task->ended) {
        all_ended = false;
        if (task->active_watcher != nullptr) task->active_watcher->cancel();
      }
    }
    return all_ended ? -1 : 0;
  }

  void DrainAndClosePendingFds() {
    common::MutexLock lock(mutex_);
    while (!pending_fds_.empty()) {
      ::close(pending_fds_.front());
      pending_fds_.pop_front();
    }
    has_pending_fds_.store(false, std::memory_order_release);
  }

  int TryPopPendingFd() {
    if (!has_pending_fds_.load(std::memory_order_acquire)) return -1;
    common::MutexLock lock(mutex_);
    if (pending_fds_.empty()) {
      has_pending_fds_.store(false, std::memory_order_release);
      return -1;
    }
    const int fd = pending_fds_.front();
    pending_fds_.pop_front();
    has_pending_fds_.store(!pending_fds_.empty(), std::memory_order_release);
    return fd;
  }

  static void CloseTask(Task* task, FdWatcher* watcher) {
    if (watcher != nullptr) watcher->detach();
    if (task->fd < 0) return;
    ::close(task->fd);
    task->fd = -1;
  }

  bool WriteAll(int fd, FdWatcher* watcher, std::string_view bytes) const {
    return WriteAllWith(fd, bytes, [this, fd, watcher](short* fatal_revents) {
      if (stopping_.load(std::memory_order_acquire)) {
        *fatal_revents = POLLERR;
        return 1;
      }
      short revents = 0;
      const int prc = watcher->waitWrite(fd, 1000, &revents);
      if (stopping_.load(std::memory_order_acquire)) {
        *fatal_revents = POLLERR;
        return 1;
      }
      if (prc > 0) {
        *fatal_revents = static_cast<short>(static_cast<unsigned short>(revents) &
                                            static_cast<unsigned short>(POLLERR | POLLNVAL));
      }
      return prc;
    });
  }

  static void TrimScratch(std::vector<std::string_view>* args, std::string* out) {
    args->clear();
    if (args->capacity() > kMaxRetainedArgsCapacity) {
      std::vector<std::string_view>().swap(*args);
      args->reserve(16);
    }
    if (out->capacity() > kMaxRetainedOutBufferBytes) std::string().swap(*out);
  }

  bool ProcessInput(Task* task, protocol::RespCodec* codec, std::vector<std::string_view>* args,
                    std::string* out, FdWatcher* watcher) {
    const bool is_replica = config_ != nullptr && config_->role == ServerRole::kReplica;
    const bool repl_master = repl_worker_ != nullptr;
    const protocol::RespCodec::AcceptFn accept = repl_master ? &AcceptMasterCommand : nullptr;

    if (!is_replica) {
      const std::uint64_t batch_now_us = common::NowMicros();
      std::size_t pending_ok_runs = 0;
      std::array<std::string_view, kMaxFastGetBatch> get_keys;
      std::size_t get_count = 0;
      auto flush_ok_runs = [&]() {
        if (pending_ok_runs > 0) {
          protocol::AppendOkRun(pending_ok_runs, out);
          pending_ok_runs = 0;
        }
      };
      auto flush_gets = [&]() {
        if (get_count == 0) return;
        engine_->GetBatchVisit(
            std::span<const std::string_view>(get_keys).first(get_count), batch_now_us,
            [out](std::size_t, cache::StringLookupStatus st, std::string_view val) {
              if (st == cache::StringLookupStatus::kFound) {
                protocol::AppendBulkStringFast(val, out);
              } else if (st == cache::StringLookupStatus::kNotFound) {
                protocol::AppendNullBulkFast(out);
              } else {
                protocol::AppendErrorFast(command::kWrongTypeError, out);
              }
            });
        get_count = 0;
      };

      for (;;) {
        const protocol::FastCommand fast = codec->TryNextFastCommand();
        if (fast.kind == protocol::FastCommandKind::kGet) {
          flush_ok_runs();
          get_keys[get_count++] = fast.key;
          if (get_count == kMaxFastGetBatch) flush_gets();
          continue;
        }
        if (fast.kind == protocol::FastCommandKind::kSet) {
          flush_gets();
          engine_->SetPlainString(fast.key, fast.value, batch_now_us);
          ++pending_ok_runs;
          continue;
        }

        flush_gets();
        flush_ok_runs();
        if (!codec->NextCommandViews(args, accept)) break;
        if (args->empty()) continue;
        if (repl_master && IsCacheReplCommand(*args)) {
          auto frame = repl::DecodeFrame(*args);
          if (!frame || frame->subcmd != repl::Subcmd::kHello) {
            protocol::AppendErrorFast("ERR invalid repl frame or version", out);
            continue;
          }
          watcher->detach();
          const int repl_fd = task->fd;
          task->fd = -1;
          std::string pending;
          pending.swap(*out);
          repl_worker_->Enqueue(repl_fd, std::move(*frame), std::move(pending));
          return false;
        }
        dispatcher_->Execute(*args, *engine_, batch_now_us, out);
      }
      flush_gets();
      flush_ok_runs();
    } else {
      const std::uint64_t batch_now_us = common::NowMicros();
      while (codec->NextCommandViews(args)) {
        if (args->empty()) continue;
        if (slave_replicator_ != nullptr) {
          slave_replicator_->ExecuteReadViews(*args, batch_now_us, config_->replica_reads, out);
        } else {
          protocol::AppendErrorFast("TRYAGAIN replica is unavailable", out);
        }
      }
    }
    if (!codec->HasProtocolError()) {
      codec->Compact();
      return true;
    }
    protocol::AppendErrorFast("ERR " + codec->ProtocolError(), out);
    WriteAll(task->fd, watcher, *out);
    return false;
  }

  void ConnectionRoutine(Task* task) {
    std::string out;
    std::vector<std::string_view> args;
    args.reserve(16);
    while (!stopping_.load(std::memory_order_acquire)) {
      if (task->fd < 0) {
        idle_tasks_.push(task);
        co_yield_ct();
        continue;
      }

      FdWatcher watcher;
      ActiveWatcherScope watcher_scope(task, &watcher);
      try {
        protocol::RespCodec codec(
            std::size_t{64} * 1024 * 1024, std::size_t{64} * 1024 * 1024,
            repl_worker_ != nullptr ? kReplicationMaxArrayElements : kClientMaxArrayElements);
        bool wait_before_read = false;
        while (!stopping_.load(std::memory_order_acquire)) {
          if (wait_before_read) {
            const int wrc = watcher.waitRead(task->fd, -1);
            if (stopping_.load(std::memory_order_acquire)) {
              CloseTask(task, &watcher);
              break;
            }
            if (wrc < 0 && errno == EINTR) continue;
            if (wrc <= 0) {
              CloseTask(task, &watcher);
              break;
            }
            wait_before_read = false;
          }

          const std::span<char> read_buf = codec.PrepareReadBuffer(kReadChunkBytes);
          if (read_buf.empty()) {
            out.clear();
            protocol::AppendErrorFast("ERR " + codec.ProtocolError(), &out);
            WriteAll(task->fd, &watcher, out);
            CloseTask(task, &watcher);
            break;
          }
          const ssize_t ret = RawRead(task->fd, read_buf.data(), read_buf.size());
          if (ret > 0) {
            const bool filled = static_cast<std::size_t>(ret) == read_buf.size();
            codec.CommitReadBytes(static_cast<std::size_t>(ret));

            out.clear();
            const bool ok = ProcessInput(task, &codec, &args, &out, &watcher);
            const bool write_ok = ok && (out.empty() || WriteAll(task->fd, &watcher, out));
            TrimScratch(&args, &out);
            if (!write_ok) {
              CloseTask(task, &watcher);
              break;
            }
            wait_before_read = !filled;
            continue;
          }

          if (ret < 0 && errno == EINTR) continue;
          if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            wait_before_read = true;
            continue;
          }

          CloseTask(task, &watcher);
          break;
        }
        if (task->fd >= 0) CloseTask(task, &watcher);
      } catch (const std::exception& ex) {
        fprintf(stderr, "connection routine error: %s\n", ex.what());
        CloseTask(task, &watcher);
      }

      TrimScratch(&args, &out);
      if (stopping_.load(std::memory_order_acquire)) break;
      if (const int next_fd = TryPopPendingFd(); next_fd >= 0) task->fd = next_fd;
    }
    if (task->fd >= 0) CloseTask(task, nullptr);
    task->ended = true;
  }

  void ReapFds() {
    if (stopping_.load(std::memory_order_acquire)) return;
    const std::size_t available = idle_tasks_.size() + (max_coroutines_ - created_coroutines_);
    if (available == 0 || !has_pending_fds_.load(std::memory_order_acquire)) {
      return;
    }

    std::vector<int> ready_fds;
    {
      common::MutexLock lock(mutex_);
      const std::size_t take = std::min(pending_fds_.size(), available);
      ready_fds.reserve(take);
      for (std::size_t i = 0; i < take; ++i) {
        ready_fds.push_back(pending_fds_.front());
        pending_fds_.pop_front();
      }
      has_pending_fds_.store(!pending_fds_.empty(), std::memory_order_release);
    }

    for (int fd : ready_fds) {
      Task* task = nullptr;
      if (!idle_tasks_.empty()) {
        task = idle_tasks_.top();
        idle_tasks_.pop();
        task->fd = fd;
      } else {
        auto owned = std::make_unique<Task>();
        owned->fd = fd;
        Task* raw_task = owned.get();
        raw_task->coroutine = co_create([this, raw_task]() { ConnectionRoutine(raw_task); });
        if (raw_task->coroutine == nullptr) {
          ::close(fd);
          continue;
        }
        owned_tasks_.push_back(std::move(owned));
        task = raw_task;
        ++created_coroutines_;
      }
      co_resume(task->coroutine);
    }
  }

  void ReapFdsRoutine() {
    FdWatcher notifier_watcher;
    reap_watcher_ = &notifier_watcher;
    const int notifier_fd = fd_notifier_.readFd();
    while (!stopping_.load(std::memory_order_acquire)) {
      ReapFds();
      if (stopping_.load(std::memory_order_acquire)) break;
      const int rc = notifier_watcher.waitRead(notifier_fd, -1);
      if (rc > 0) (void)fd_notifier_.drain();
    }
    notifier_watcher.detach();
    reap_watcher_ = nullptr;
    reap_ended_ = true;
  }

  int worker_id_;
  std::size_t max_coroutines_ = 1;
  std::size_t created_coroutines_ = 0;
  const ServerConfig* config_;
  cache::CacheEngine* engine_;
  const command::CommandDispatcher* dispatcher_;
  repl::SlaveReplicator* slave_replicator_;
  ReplicationWorker* repl_worker_;
  conn_util::FdNotifier fd_notifier_;
  FdWatcher* reap_watcher_ = nullptr;
  bool reap_ended_ = false;
  std::vector<std::unique_ptr<Task>> owned_tasks_;
  std::stack<Task*> idle_tasks_;
  common::Mutex mutex_;
  std::deque<int> pending_fds_ CACHE_GUARDED_BY(mutex_);
  std::atomic<bool> has_pending_fds_{false};
  std::atomic<bool> stopping_{false};
  std::thread thread_;
};

void ApplyLowLatencySocketOptions(int fd, int busy_poll_us) noexcept {
#if defined(__linux__) && defined(SO_BUSY_POLL)
  if (busy_poll_us > 0) {
    (void)::setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &busy_poll_us, sizeof(busy_poll_us));
  }
#else
  (void)busy_poll_us;
#endif
#if defined(__linux__) && defined(TCP_QUICKACK)
  int quickack = 1;
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &quickack, sizeof(quickack));
#else
  (void)fd;
#endif
}

struct AcceptContext {
  int listen_fd = -1;
  int busy_poll_us = 0;
  std::vector<std::unique_ptr<Worker>>* workers = nullptr;
  const std::atomic<bool>* stop_requested = nullptr;
  FdWatcher* listen_watcher = nullptr;
  bool ended = false;
};

int AcceptStopTick(void* arg) {
  auto* ctx = static_cast<AcceptContext*>(arg);
  if (!ctx->stop_requested->load(std::memory_order_acquire)) return 0;
  if (!ctx->ended && ctx->listen_watcher != nullptr) ctx->listen_watcher->cancel();
  return ctx->ended ? -1 : 0;
}

void AcceptRoutine(AcceptContext* ctx) {
  FdWatcher listen_watcher;
  ctx->listen_watcher = &listen_watcher;
  std::size_t next_worker = 0;
  while (!ctx->stop_requested->load(std::memory_order_acquire)) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    const int fd = ::accept(ctx->listen_fd, reinterpret_cast<sockaddr*>(&addr), &len);
    if (fd < 0) {
      if (errno == EINTR) continue;
      if (errno == EMFILE || errno == ENFILE) {
        co_poll(nullptr, 0, 50);
      } else {
        listen_watcher.waitRead(ctx->listen_fd, 1000);
      }
      continue;
    }
    if (conn_util::SetNonBlocking(fd) != 0) {
      ::close(fd);
      continue;
    }
    (void)conn_util::SetTcpNoDelay(fd);
    ApplyLowLatencySocketOptions(fd, ctx->busy_poll_us);
    (*ctx->workers)[next_worker]->DispatchFd(fd);
    next_worker = (next_worker + 1) % ctx->workers->size();
  }
  listen_watcher.detach();
  ctx->listen_watcher = nullptr;
  ctx->ended = true;
}

}  // namespace

Server::Server(ServerConfig config, cache::CacheEngine* engine,
               repl::SlaveReplicator* slave_replicator, repl::MasterReplicator* master_replicator)
    : config_(std::move(config)),
      engine_(engine),
      slave_replicator_(slave_replicator),
      master_replicator_(master_replicator) {}

void Server::RequestStop() noexcept { stop_requested_.store(true, std::memory_order_release); }

std::uint16_t Server::BoundPort() const noexcept {
  return bound_port_.load(std::memory_order_acquire);
}

int Server::Run() {
  if (engine_ == nullptr) {
    fprintf(stderr, "cache engine is null\n");
    return 1;
  }
  config_.worker_count = std::max(1, config_.worker_count);
  config_.coroutine_count_per_worker = std::max(1, config_.coroutine_count_per_worker);

  const int listen_fd =
      conn_util::CreateTcpListenSocket(conn_util::Endpoint(config_.host, config_.port), 1024);
  if (listen_fd < 0) {
    fprintf(stderr, "failed to listen on %s:%u: %s\n", config_.host.c_str(),
            static_cast<unsigned>(config_.port), strerror(errno));
    return 1;
  }

  sockaddr_in bound_addr{};
  socklen_t bound_len = sizeof(bound_addr);
  if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&bound_addr), &bound_len) == 0) {
    bound_port_.store(ntohs(bound_addr.sin_port), std::memory_order_release);
  } else {
    bound_port_.store(config_.port, std::memory_order_release);
  }

  std::unique_ptr<ReplicationWorker> repl_worker;
  if (config_.role == ServerRole::kMaster && master_replicator_ != nullptr) {
    repl_worker = std::make_unique<ReplicationWorker>(master_replicator_);
    if (!repl_worker->Valid()) {
      fprintf(stderr, "failed to initialize replication worker notifier\n");
      bound_port_.store(0, std::memory_order_release);
      ::close(listen_fd);
      return 1;
    }
  }

  std::vector<std::unique_ptr<Worker>> workers;
  workers.reserve(static_cast<std::size_t>(config_.worker_count));
  for (int i = 0; i < config_.worker_count; ++i) {
    auto worker = std::make_unique<Worker>(i, &config_, engine_, &dispatcher_, slave_replicator_,
                                           repl_worker.get());
    if (!worker->Valid()) {
      fprintf(stderr, "failed to initialize worker notifier\n");
      bound_port_.store(0, std::memory_order_release);
      ::close(listen_fd);
      return 1;
    }
    workers.push_back(std::move(worker));
  }
  if (repl_worker != nullptr) {
    repl_worker->Start();
  }
  for (auto& worker : workers) {
    worker->Start(config_.coroutine_count_per_worker);
  }

  if (co::ThreadEnv::Init()) {
    co::EventLoopOptions main_opts;
    main_opts.idle_wait_ms = 1;
    main_opts.busy_poll_us = 0;
    (void)co::ThreadEnv::SetEventLoopOptions(main_opts);

    AcceptContext accept_ctx{listen_fd, config_.busy_poll_us, &workers, &stop_requested_, nullptr,
                             false};
    Coroutine* accept_coroutine = co_create([&accept_ctx]() { AcceptRoutine(&accept_ctx); });
    if (accept_coroutine != nullptr) {
      co_resume(accept_coroutine);
      co_eventloop(&AcceptStopTick, &accept_ctx);
      if (accept_ctx.ended) co_free(accept_coroutine);
    }
  }

  bound_port_.store(0, std::memory_order_release);
  ::close(listen_fd);

  // Stop and join all business workers before stopping ReplicationWorker so
  // no worker can enqueue onto repl_worker after shutdown begins.
  for (auto& worker : workers) worker->RequestStop();
  for (auto& worker : workers) worker->Join();
  if (repl_worker != nullptr) repl_worker->Stop();
  return 0;
}

}  // namespace net
