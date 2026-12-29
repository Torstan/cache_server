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
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#if defined(__APPLE__)
#include <pthread/qos.h>
#include <time.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif
#include <list>
#include <memory>
#include <mutex>
#include <stack>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "co_routine.h"
#include "command/command_util.h"
#include "common/parse_utils.h"
#include "common/time.h"
#include "conn_util/endpoint.h"
#include "conn_util/fd_notifier.h"
#include "conn_util/socket_utils.h"
#if defined(__APPLE__)
#include "net/adaptive_coalescer.h"
#endif
#include "protocol/resp_codec.h"
#include "protocol/response.h"
#include "repl/master_replicator.h"
#include "repl/repl_frame.h"
#include "repl/slave_replicator.h"
#include "thread_worker.h"

namespace net {
namespace {

using co::co_create;
using co::co_poll;
using co::co_resume;
using co::co_yield_ct;
using co::Coroutine;
using co::FdWatcher;
using co::ThreadWorker;

constexpr std::size_t kPendingFdLimit = 4096;
constexpr std::size_t kPendingReplLimit = 64;
constexpr std::size_t kClientMaxArrayElements = 1024;
constexpr std::size_t kReplicationMaxArrayElements = 1'000'000;
constexpr std::size_t kMaxRetainedOutBufferBytes = 64 * 1024;
constexpr std::size_t kMaxRetainedArgsCapacity = 256;
constexpr std::size_t kReadChunkBytes = 32 * 1024;
constexpr std::size_t kMaxFastGetBatch = 64;
constexpr int kWritePollMaxTimeouts = 30;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr std::size_t kWorkerCoroutineStackBytes = 256 * 1024;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr std::size_t kWorkerCoroutineStackBytes = 256 * 1024;
#else
constexpr std::size_t kWorkerCoroutineStackBytes = 64 * 1024;
#endif
#else
constexpr std::size_t kWorkerCoroutineStackBytes = 64 * 1024;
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

bool IsCacheReplCommand(const std::vector<std::string_view>& args) {
  return !args.empty() && common::EqualsIgnoreCaseAscii(args[0], "CACHE.REPL");
}

bool AcceptMasterCommand(std::string_view name, std::size_t count) {
  return count <= kClientMaxArrayElements || common::EqualsIgnoreCaseAscii(name, "CACHE.REPL");
}

bool WriteAllBlockingPoll(int fd, std::string_view bytes) {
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
      struct pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      const int prc = ::poll(&pfd, 1, 1000);
      if (prc < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (prc == 0) {
        if (++timeouts >= kWritePollMaxTimeouts) return false;
        continue;
      }
      if ((static_cast<unsigned short>(pfd.revents) &
           static_cast<unsigned short>(POLLERR | POLLHUP | POLLNVAL)) != 0) {
        return false;
      }
      continue;
    }
    return false;
  }
  return true;
}

// Dedicated off-worker replication handler so MasterReplicator::Poll() and
// multi-megabyte snapshot encoding/transmission never stall business workers.
class ReplicationWorker {
 public:
  explicit ReplicationWorker(repl::MasterReplicator* master_replicator)
      : master_replicator_(master_replicator) {}

  void Start() {
    std::thread([this]() { Run(); }).detach();
  }

  void Enqueue(int fd, repl::Frame hello, std::string pending_out) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (queue_.size() >= kPendingReplLimit) {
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
    cv_.notify_one();
  }

 private:
  struct Request {
    int fd = -1;
    repl::Frame hello;
    std::string pending_out;
  };

  void Run() {
    for (;;) {
      Request req;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this]() { return !queue_.empty(); });
        req = std::move(queue_.front());
        queue_.pop_front();
      }
      if (master_replicator_ != nullptr) {
        auto frames = master_replicator_->Poll(req.hello, 4096);
        bool ok = req.pending_out.empty() || WriteAllBlockingPoll(req.fd, req.pending_out);
        for (const repl::Frame& outbound : frames) {
          if (!ok) break;
          ok = WriteAllBlockingPoll(req.fd, repl::EncodeFrame(outbound));
        }
      }
      ::close(req.fd);
    }
  }

  repl::MasterReplicator* master_replicator_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Request> queue_;
};

struct Task {
  Coroutine* coroutine = nullptr;
  int fd = -1;
};

class Worker {
 public:
  Worker(int worker_id, const ServerConfig* config, cache::CacheEngine* engine,
         const command::CommandDispatcher* dispatcher, repl::SlaveReplicator* slave_replicator,
         repl::MasterReplicator* master_replicator, ReplicationWorker* repl_worker)
      : worker_id_(worker_id),
        config_(config),
        engine_(engine),
        dispatcher_(dispatcher),
        slave_replicator_(slave_replicator),
        master_replicator_(master_replicator),
        repl_worker_(repl_worker) {}

  bool Valid() const { return fd_notifier_.valid(); }

  void DispatchFd(int fd) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (pending_fds_.size() >= kPendingFdLimit) {
        ::close(fd);
        return;
      }
      pending_fds_.push_back(fd);
      has_pending_fds_.store(true, std::memory_order_release);
    }
    (void)fd_notifier_.notify();
  }

  void Run(int coroutine_count) {
    if (!fd_notifier_.valid()) return;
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
    co_resume(reap_coroutine);

    ThreadWorker worker(worker_id_);
#if defined(__APPLE__)
    if (config_ != nullptr && config_->enable_coalesce && config_->worker_count > 1) {
      worker.run_loop(false);
      co::co_eventloop(&Worker::OnLoopTick, this);
      return;
    }
#endif
    worker.run_loop();
  }

 private:
#if defined(__APPLE__)
  struct ActiveConnectionGuard {
    std::size_t* counter;
    explicit ActiveConnectionGuard(std::size_t* c) : counter(c) { ++(*counter); }
    ~ActiveConnectionGuard() { --(*counter); }
    ActiveConnectionGuard(const ActiveConnectionGuard&) = delete;
    ActiveConnectionGuard& operator=(const ActiveConnectionGuard&) = delete;
  };

  static int OnLoopTick(void* arg) {
    auto* self = static_cast<Worker*>(arg);
    ThreadWorker(self->worker_id_).run_loop(false);
    self->MaybeCoalesce();
    return 0;
  }

  void MaybeCoalesce() {
    const std::uint32_t events = std::exchange(tick_io_events_, 0);
    const std::uint32_t commands = std::exchange(tick_commands_, 0);
    if (events == 0 || active_connections_ < AdaptiveCoalescer::kMinActiveConnections) {
      coalescer_.Reset();
      has_last_tick_ = false;
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    std::uint64_t elapsed_us = 0;
    if (has_last_tick_) {
      const auto diff = now - last_tick_;
      if (diff > std::chrono::steady_clock::duration::zero()) {
        elapsed_us = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(diff).count());
      }
    }
    last_tick_ = now;
    has_last_tick_ = true;
    const std::uint32_t sleep_us =
        coalescer_.OnTick(active_connections_, events, commands, elapsed_us);
    if (sleep_us > 0) {
      struct timespec ts{0, static_cast<long>(sleep_us) * 1000L};
      ::nanosleep(&ts, nullptr);
    }
  }
#endif

  int TryPopPendingFd() {
    if (!has_pending_fds_.load(std::memory_order_acquire)) return -1;
    std::lock_guard<std::mutex> lock(mutex_);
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

  static bool WriteAll(int fd, FdWatcher* watcher, std::string_view bytes) {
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
        const int prc = watcher->waitWrite(fd, 1000, &revents);
        if (prc < 0) {
          if (errno == EINTR) continue;
          return false;
        }
        if (prc == 0) {
          if (++timeouts >= kWritePollMaxTimeouts) return false;
          continue;
        }
        if ((static_cast<unsigned short>(revents) &
             static_cast<unsigned short>(POLLERR | POLLNVAL)) != 0) {
          return false;
        }
        continue;
      }
      return false;
    }
    return true;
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
    const bool repl_master = master_replicator_ && config_ && config_->role == ServerRole::kMaster;
    const protocol::RespCodec::AcceptFn accept = repl_master ? &AcceptMasterCommand : nullptr;

    if (!is_replica) {
      const std::uint64_t batch_now_us = common::NowMicros();
      std::size_t pending_ok_runs = 0;
      std::string_view get_keys[kMaxFastGetBatch];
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
            get_keys, get_count, batch_now_us,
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
#if defined(__APPLE__)
          ++tick_commands_;
#endif
          get_keys[get_count++] = fast.key;
          if (get_count == kMaxFastGetBatch) flush_gets();
          continue;
        }
        if (fast.kind == protocol::FastCommandKind::kSet) {
          flush_gets();
#if defined(__APPLE__)
          ++tick_commands_;
#endif
          engine_->SetPlainString(fast.key, fast.value, batch_now_us);
          ++pending_ok_runs;
          continue;
        }

        flush_gets();
        flush_ok_runs();
        if (!codec->NextCommandViewsFn(args, accept)) break;
        if (args->empty()) continue;
#if defined(__APPLE__)
        ++tick_commands_;
#endif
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
        dispatcher_->ExecuteDirect(*args, *engine_, batch_now_us, out);
      }
      flush_gets();
      flush_ok_runs();
    } else {
      const std::uint64_t batch_now_us = common::NowMicros();
      while (codec->NextCommandViewsFn(args, accept)) {
        if (args->empty()) continue;
#if defined(__APPLE__)
        ++tick_commands_;
#endif
        if (slave_replicator_ != nullptr) {
          slave_replicator_->ExecuteReadViewsDirect(*args, batch_now_us, config_->replica_reads,
                                                    out);
        } else {
          protocol::AppendErrorFast("TRYAGAIN replica is unavailable", out);
        }
      }
    }
    if (!codec->HasProtocolError()) {
      codec->Compact();
      return true;
    }
    protocol::PackResponse(protocol::Response::Error("ERR " + codec->ProtocolError()), out);
    WriteAll(task->fd, watcher, *out);
    return false;
  }

  void ConnectionRoutine(Task* task) {
    std::string out;
    std::vector<std::string_view> args;
    args.reserve(16);
    for (;;) {
      if (task->fd < 0) {
        idle_tasks_.push(task);
        co_yield_ct();
        continue;
      }

      const bool repl_listener = config_ != nullptr && config_->role == ServerRole::kMaster &&
                                 master_replicator_ != nullptr;
      protocol::RespCodec codec(
          64 * 1024 * 1024, 64 * 1024 * 1024,
          repl_listener ? kReplicationMaxArrayElements : kClientMaxArrayElements);
      FdWatcher watcher;
#if defined(__APPLE__)
      ActiveConnectionGuard active_guard(&active_connections_);
#endif
      bool wait_before_read = false;
      for (;;) {
        if (wait_before_read) {
          const int wrc = watcher.waitRead(task->fd, -1);
          if (wrc < 0 && errno == EINTR) continue;
          if (wrc <= 0) {
            CloseTask(task, &watcher);
            break;
          }
          wait_before_read = false;
        }

        char* read_ptr = nullptr;
        std::size_t read_cap = 0;
        if (!codec.PrepareReadBuffer(kReadChunkBytes, &read_ptr, &read_cap)) {
          out.clear();
          protocol::PackResponse(protocol::Response::Error("ERR " + codec.ProtocolError()), &out);
          WriteAll(task->fd, &watcher, out);
          CloseTask(task, &watcher);
          break;
        }
        const ssize_t ret = RawRead(task->fd, read_ptr, read_cap);
        if (ret > 0) {
#if defined(__APPLE__)
          ++tick_io_events_;
#endif
          const bool filled = static_cast<std::size_t>(ret) == read_cap;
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

      TrimScratch(&args, &out);
      if (const int next_fd = TryPopPendingFd(); next_fd >= 0) task->fd = next_fd;
    }
  }

  void ReapFds() {
    const std::size_t available = idle_tasks_.size() + (max_coroutines_ - created_coroutines_);
    if (available == 0 || !has_pending_fds_.load(std::memory_order_acquire)) {
      return;
    }

    std::vector<int> ready_fds;
    {
      std::lock_guard<std::mutex> lock(mutex_);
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
        task = new Task{nullptr, fd};
        task->coroutine = co_create([this, task]() { ConnectionRoutine(task); });
        if (task->coroutine == nullptr) {
          ::close(fd);
          delete task;
          continue;
        }
        ++created_coroutines_;
      }
      co_resume(task->coroutine);
    }
  }

  void ReapFdsRoutine() {
    FdWatcher notifier_watcher;
    const int notifier_fd = fd_notifier_.readFd();
    for (;;) {
      ReapFds();
      const int rc = notifier_watcher.waitRead(notifier_fd, -1);
      if (rc > 0) (void)fd_notifier_.drain();
    }
  }

  int worker_id_;
  std::size_t max_coroutines_ = 1;
  std::size_t created_coroutines_ = 0;
  const ServerConfig* config_;
  cache::CacheEngine* engine_;
  const command::CommandDispatcher* dispatcher_;
  repl::SlaveReplicator* slave_replicator_;
  repl::MasterReplicator* master_replicator_;
  ReplicationWorker* repl_worker_;
#if defined(__APPLE__)
  std::size_t active_connections_ = 0;
  std::uint32_t tick_io_events_ = 0;
  std::uint32_t tick_commands_ = 0;
  std::chrono::steady_clock::time_point last_tick_{};
  bool has_last_tick_ = false;
  AdaptiveCoalescer coalescer_;
#endif
  conn_util::FdNotifier fd_notifier_;
  std::stack<Task*> idle_tasks_;
  std::mutex mutex_;
  std::list<int> pending_fds_;
  std::atomic<bool> has_pending_fds_{false};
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

void AcceptRoutine(int listen_fd, int busy_poll_us, std::vector<std::unique_ptr<Worker>>* workers) {
  FdWatcher listen_watcher;
  std::size_t next_worker = 0;
  for (;;) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    const int fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len);
    if (fd < 0) {
      if (errno == EINTR) continue;
      if (errno == EMFILE || errno == ENFILE) {
        co_poll(nullptr, 0, 50);
      } else {
        listen_watcher.waitRead(listen_fd, 1000);
      }
      continue;
    }
    if (conn_util::SetNonBlocking(fd) != 0) {
      ::close(fd);
      continue;
    }
    (void)conn_util::SetTcpNoDelay(fd);
    ApplyLowLatencySocketOptions(fd, busy_poll_us);
    (*workers)[next_worker]->DispatchFd(fd);
    next_worker = (next_worker + 1) % workers->size();
  }
}

}  // namespace

Server::Server(ServerConfig config, cache::CacheEngine* engine,
               repl::SlaveReplicator* slave_replicator, repl::MasterReplicator* master_replicator)
    : config_(std::move(config)),
      engine_(engine),
      slave_replicator_(slave_replicator),
      master_replicator_(master_replicator) {}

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

  std::unique_ptr<ReplicationWorker> repl_worker;
  if (config_.role == ServerRole::kMaster && master_replicator_ != nullptr) {
    repl_worker = std::make_unique<ReplicationWorker>(master_replicator_);
  }

  std::vector<std::unique_ptr<Worker>> workers;
  workers.reserve(static_cast<std::size_t>(config_.worker_count));
  for (int i = 0; i < config_.worker_count; ++i) {
    auto worker = std::make_unique<Worker>(i, &config_, engine_, &dispatcher_, slave_replicator_,
                                           master_replicator_, repl_worker.get());
    if (!worker->Valid()) {
      fprintf(stderr, "failed to initialize worker notifier\n");
      ::close(listen_fd);
      return 1;
    }
    workers.push_back(std::move(worker));
  }
  if (repl_worker != nullptr) {
    repl_worker->Start();
  }
  for (auto& worker : workers) {
    Worker* worker_ptr = worker.get();
    const int coroutine_count = config_.coroutine_count_per_worker;
    std::thread([worker_ptr, coroutine_count]() { worker_ptr->Run(coroutine_count); }).detach();
  }

  const int busy_poll_us = config_.busy_poll_us;
  Coroutine* accept_coroutine = co_create(
      [listen_fd, busy_poll_us, &workers]() { AcceptRoutine(listen_fd, busy_poll_us, &workers); });
  co_resume(accept_coroutine);

  ThreadWorker main_worker(-1);
  main_worker.run_loop();
  return 0;
}

}  // namespace net
