#include "net/server.h"

#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#if defined(__APPLE__)
#include <time.h>

#include <chrono>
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

using co::Coroutine;
using co::FdWatcher;
using co::ThreadWorker;
using co::co_create;
using co::co_poll;
using co::co_resume;
using co::co_yield_ct;

constexpr std::size_t kPendingFdLimit = 4096;
constexpr std::size_t kClientMaxArrayElements = 1024;
constexpr std::size_t kReplicationMaxArrayElements = 1'000'000;
constexpr std::size_t kMaxRetainedOutBufferBytes = 64 * 1024;
constexpr std::size_t kMaxRetainedArgsCapacity = 256;
constexpr int kWritePollMaxTimeouts = 30;

using ReadFn = ssize_t (*)(int, void*, std::size_t);
using WriteFn = ssize_t (*)(int, const void*, std::size_t);

ssize_t RawRead(int fd, void* buf, std::size_t len) {
#if defined(RTLD_NEXT)
  static const ReadFn fn = []() {
    auto resolved = reinterpret_cast<ReadFn>(::dlsym(RTLD_NEXT, "read"));
    return resolved ? resolved : &::read;
  }();
  return fn(fd, buf, len);
#else
  return ::read(fd, buf, len);
#endif
}

ssize_t RawWrite(int fd, const void* buf, std::size_t len) {
#if defined(RTLD_NEXT)
  static const WriteFn fn = []() {
    auto resolved = reinterpret_cast<WriteFn>(::dlsym(RTLD_NEXT, "write"));
    return resolved ? resolved : &::write;
  }();
  return fn(fd, buf, len);
#else
  return ::write(fd, buf, len);
#endif
}

bool IsCacheReplCommand(const std::vector<std::string_view>& args) {
  return !args.empty() && args[0].size() == 10 &&
         common::ToUpperAscii(args[0]) == "CACHE.REPL";
}

class Worker;

struct Task {
  Coroutine* coroutine = nullptr;
  Worker* worker = nullptr;
  int fd = -1;
  cache::CacheEngine* engine = nullptr;
  const command::CommandDispatcher* dispatcher = nullptr;
  const ServerConfig* config = nullptr;
  repl::SlaveReplicator* slave_replicator = nullptr;
  repl::MasterReplicator* master_replicator = nullptr;
};

class Worker {
 public:
  Worker(int worker_id, const ServerConfig* config, cache::CacheEngine* engine,
         const command::CommandDispatcher* dispatcher,
         repl::SlaveReplicator* slave_replicator,
         repl::MasterReplicator* master_replicator)
      : worker_id_(worker_id),
        config_(config),
        engine_(engine),
        dispatcher_(dispatcher),
        slave_replicator_(slave_replicator),
        master_replicator_(master_replicator) {}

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
    max_coroutines_ = static_cast<std::size_t>(std::max(1, coroutine_count));
    created_coroutines_ = 0;

    Coroutine* reap_coroutine = co_create([this]() { ReapFdsRoutine(this); });
    co_resume(reap_coroutine);

    ThreadWorker worker(worker_id_);
#if defined(__APPLE__)
    if (config_ != nullptr && config_->worker_count > 1) {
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
    if (events == 0 ||
        active_connections_ < AdaptiveCoalescer::kMinActiveConnections) {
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
      const ssize_t ret =
          RawWrite(fd, bytes.data() + written, bytes.size() - written);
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
        if ((revents & (POLLERR | POLLNVAL)) != 0) return false;
        continue;
      }
      return false;
    }
    return true;
  }

  static bool ProcessInput(Task* task, protocol::RespCodec* codec,
                           std::vector<std::string_view>* args,
                           std::string* out, FdWatcher* watcher) {
    const bool repl_master = task->master_replicator && task->config &&
                             task->config->role == ServerRole::kMaster;
    std::function<bool(std::string_view, std::size_t)> accept;
    if (repl_master) {
      accept = [](std::string_view name, std::size_t count) {
        return count <= kClientMaxArrayElements ||
               (name.size() == 10 && common::ToUpperAscii(name) == "CACHE.REPL");
      };
    }

    while (codec->NextCommandViews(args, accept)) {
      if (args->empty()) continue;
#if defined(__APPLE__)
      ++task->worker->tick_commands_;
#endif
      if (repl_master && IsCacheReplCommand(*args)) {
        std::vector<std::string> repl_args;
        repl_args.reserve(args->size());
        for (std::string_view arg : *args) repl_args.emplace_back(arg);
        auto frame = repl::DecodeFrame(repl_args);
        if (!frame || frame->subcmd != repl::Subcmd::kHello) {
          protocol::PackResponse(
              protocol::Response::Error("ERR invalid repl frame or version"), out);
          continue;
        }
        auto frames = task->master_replicator->Poll(*frame, 4096);
        if (!out->empty() && !WriteAll(task->fd, watcher, *out)) return false;
        out->clear();
        for (const repl::Frame& outbound : frames) {
          if (!WriteAll(task->fd, watcher, repl::EncodeFrame(outbound))) {
            return false;
          }
        }
        return false;
      }
      if (task->config && task->config->role == ServerRole::kReplica) {
        auto response =
            task->slave_replicator
                ? task->slave_replicator->ExecuteReadViews(
                      *args, common::NowMicros(), task->config->replica_reads)
                : protocol::Response::Error("TRYAGAIN replica is unavailable");
        protocol::PackResponse(response, out);
        continue;
      }
      protocol::PackResponse(
          task->dispatcher->Execute(*args, *task->engine, common::NowMicros()),
          out);
    }
    if (!codec->HasProtocolError()) {
      codec->Compact();
      return true;
    }
    protocol::PackResponse(
        protocol::Response::Error("ERR " + codec->ProtocolError()), out);
    WriteAll(task->fd, watcher, *out);
    return false;
  }

  static void ConnectionRoutine(Task* task) {
    std::stack<Task*>& idle_tasks = IdleTasks();

    char buffer[16 * 1024];
    std::string out;
    std::vector<std::string_view> args;
    args.reserve(16);
    for (;;) {
      if (task->fd < 0) {
        idle_tasks.push(task);
        co_yield_ct();
        continue;
      }

      const bool repl_listener = task->config != nullptr &&
                                 task->config->role == ServerRole::kMaster &&
                                 task->master_replicator != nullptr;
      protocol::RespCodec codec(
          64 * 1024 * 1024, 64 * 1024 * 1024,
          repl_listener ? kReplicationMaxArrayElements : kClientMaxArrayElements);
      FdWatcher watcher;
#if defined(__APPLE__)
      ActiveConnectionGuard active_guard(&task->worker->active_connections_);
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

        const ssize_t ret = RawRead(task->fd, buffer, sizeof(buffer));
        if (ret > 0) {
#if defined(__APPLE__)
          ++task->worker->tick_io_events_;
#endif
          const bool filled = static_cast<std::size_t>(ret) == sizeof(buffer);
          if (!codec.AppendBytes(
                  std::string_view(buffer, static_cast<std::size_t>(ret)))) {
            out.clear();
            protocol::PackResponse(
                protocol::Response::Error("ERR " + codec.ProtocolError()), &out);
            WriteAll(task->fd, &watcher, out);
            CloseTask(task, &watcher);
            break;
          }

          out.clear();
          const bool ok = ProcessInput(task, &codec, &args, &out, &watcher);
          args.clear();
          if (args.capacity() > kMaxRetainedArgsCapacity) {
            std::vector<std::string_view>().swap(args);
            args.reserve(16);
          }
          if (!ok || (!out.empty() && !WriteAll(task->fd, &watcher, out))) {
            CloseTask(task, &watcher);
            break;
          }
          if (out.capacity() > kMaxRetainedOutBufferBytes) {
            std::string().swap(out);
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

      args.clear();
      if (args.capacity() > kMaxRetainedArgsCapacity) {
        std::vector<std::string_view>().swap(args);
        args.reserve(16);
      }
      if (out.capacity() > kMaxRetainedOutBufferBytes) {
        std::string().swap(out);
      }
      if (const int next_fd = task->worker->TryPopPendingFd(); next_fd >= 0) {
        task->fd = next_fd;
      }
    }
  }

  static std::stack<Task*>& IdleTasks() {
    static thread_local std::stack<Task*> idle_tasks;
    return idle_tasks;
  }

  void ReapFds() {
    std::stack<Task*>& idle_tasks = IdleTasks();
    const std::size_t available =
        idle_tasks.size() + (max_coroutines_ - created_coroutines_);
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
      if (!idle_tasks.empty()) {
        task = idle_tasks.top();
        idle_tasks.pop();
        task->fd = fd;
      } else {
        task = new Task{nullptr, this, fd, engine_, dispatcher_, config_,
                        slave_replicator_, master_replicator_};
        task->coroutine = co_create([task]() { ConnectionRoutine(task); });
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

  static void ReapFdsRoutine(Worker* worker) {
    FdWatcher notifier_watcher;
    const int notifier_fd = worker->fd_notifier_.readFd();
    for (;;) {
      worker->ReapFds();
      const int ret = notifier_watcher.waitRead(notifier_fd, -1);
      if (ret > 0) {
        (void)worker->fd_notifier_.drain();
      }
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
#if defined(__APPLE__)
  std::size_t active_connections_ = 0;
  std::uint32_t tick_io_events_ = 0;
  std::uint32_t tick_commands_ = 0;
  std::chrono::steady_clock::time_point last_tick_{};
  bool has_last_tick_ = false;
  AdaptiveCoalescer coalescer_;
#endif
  conn_util::FdNotifier fd_notifier_;
  std::mutex mutex_;
  std::list<int> pending_fds_;
  std::atomic<bool> has_pending_fds_{false};
};

void AcceptRoutine(int listen_fd, std::vector<std::unique_ptr<Worker>>* workers) {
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
    (*workers)[next_worker]->DispatchFd(fd);
    next_worker = (next_worker + 1) % workers->size();
  }
}

}  // namespace

Server::Server(ServerConfig config, cache::CacheEngine* engine,
               repl::SlaveReplicator* slave_replicator,
               repl::MasterReplicator* master_replicator)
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

  std::vector<std::unique_ptr<Worker>> workers;
  workers.reserve(static_cast<std::size_t>(config_.worker_count));
  for (int i = 0; i < config_.worker_count; ++i) {
    auto worker = std::make_unique<Worker>(
        i, &config_, engine_, &dispatcher_, slave_replicator_, master_replicator_);
    if (!worker->Valid()) {
      fprintf(stderr, "failed to initialize worker notifier\n");
      ::close(listen_fd);
      return 1;
    }
    workers.push_back(std::move(worker));
  }
  for (auto& worker : workers) {
    Worker* worker_ptr = worker.get();
    const int coroutine_count = config_.coroutine_count_per_worker;
    std::thread([worker_ptr, coroutine_count]() {
      worker_ptr->Run(coroutine_count);
    }).detach();
  }

  Coroutine* accept_coroutine =
      co_create([listen_fd, &workers]() { AcceptRoutine(listen_fd, &workers); });
  co_resume(accept_coroutine);

  ThreadWorker main_worker(-1);
  main_worker.run_loop();
  return 0;
}

}  // namespace net
