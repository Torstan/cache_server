#include "net/server.h"

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <stack>
#include <thread>
#include <utility>
#include <vector>

#include "co_routine.h"
#include "common/parse_utils.h"
#include "common/time.h"
#include "conn_util/endpoint.h"
#include "conn_util/socket_utils.h"
#include "protocol/resp_codec.h"
#include "protocol/response.h"
#include "repl/master_replicator.h"
#include "repl/repl_frame.h"
#include "repl/slave_replicator.h"
#include "thread_worker.h"

namespace net {
namespace {

using co::Coroutine;
using co::ThreadWorker;
using co::co_accept;
using co::co_create;
using co::co_enable_hook_sys;
using co::co_poll;
using co::co_resume;
using co::co_yield_ct;

constexpr std::size_t kPendingFdLimit = 4096;
constexpr std::size_t kClientMaxArrayElements = 1024;
constexpr std::size_t kReplicationMaxArrayElements = 1'000'000;
constexpr int kWritePollMaxTimeouts = 30;

bool IsCacheReplCommand(const std::vector<std::string>& args) {
  return !args.empty() && common::ToUpperAscii(args[0]) == "CACHE.REPL";
}

struct Task {
  Coroutine* coroutine = nullptr;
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

  void DispatchFd(int fd) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pending_fds_.size() >= kPendingFdLimit) {
      close(fd);
      return;
    }
    pending_fds_.push_back(fd);
    has_pending_fds_.store(true, std::memory_order_release);
  }

  void Run(int coroutine_count) {
    co_enable_hook_sys();
    max_coroutines_ = static_cast<std::size_t>(std::max(1, coroutine_count));
    created_coroutines_ = 0;

    Coroutine* reap_coroutine = co_create([this]() { ReapFdsRoutine(this); });
    co_resume(reap_coroutine);

    ThreadWorker worker(worker_id_);
    worker.run_loop();
  }

 private:
  static void CloseTask(Task* task) {
    if (task->fd < 0) return;
    close(task->fd);
    task->fd = -1;
  }

  static bool WriteAll(int fd, const std::string& bytes) {
    std::size_t written = 0;
    int timeouts = 0;
    while (written < bytes.size()) {
      const ssize_t ret =
          write(fd, bytes.data() + written, bytes.size() - written);
      if (ret > 0) {
        written += static_cast<std::size_t>(ret);
        timeouts = 0;
        continue;
      }
      if (ret < 0 && errno == EINTR) continue;
      if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        pollfd pfd{fd, POLLOUT | POLLERR | POLLHUP, 0};
        const int prc = co_poll(&pfd, 1, 1000);
        if (prc < 0) {
          if (errno == EINTR) continue;
          return false;
        }
        if (prc == 0) {
          if (++timeouts >= kWritePollMaxTimeouts) return false;
          continue;
        }
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return false;
        continue;
      }
      return false;
    }
    return true;
  }

  static bool ProcessInput(Task* task, protocol::RespCodec* codec,
                           std::string* out) {
    const bool repl_master = task->master_replicator && task->config &&
                             task->config->role == ServerRole::kMaster;
    while (auto command = codec->NextCommand([repl_master](std::string_view name,
                                                           std::size_t count) {
             return count <= kClientMaxArrayElements ||
                    (repl_master && common::ToUpperAscii(name) == "CACHE.REPL");
           })) {
      if (command->args.empty()) continue;
      if (repl_master && IsCacheReplCommand(command->args)) {
        auto frame = repl::DecodeFrame(command->args);
        if (!frame || frame->subcmd != repl::Subcmd::kHello) {
          protocol::PackResponse(
              protocol::Response::Error("ERR invalid repl frame or version"), out);
          continue;
        }
        auto frames = task->master_replicator->Poll(*frame, 4096);
        if (!out->empty() && !WriteAll(task->fd, *out)) return false;
        out->clear();
        for (const repl::Frame& outbound : frames) {
          if (!WriteAll(task->fd, repl::EncodeFrame(outbound))) return false;
        }
        return false;
      }
      if (task->config && task->config->role == ServerRole::kReplica) {
        auto response =
            task->slave_replicator
                ? task->slave_replicator->ExecuteRead(
                      command->args, common::NowMicros(), task->config->replica_reads)
                : protocol::Response::Error("TRYAGAIN replica is unavailable");
        protocol::PackResponse(response, out);
        continue;
      }
      protocol::PackResponse(
          task->dispatcher->Execute(command->args, *task->engine, common::NowMicros()),
          out);
    }
    if (!codec->HasProtocolError()) return true;
    protocol::PackResponse(
        protocol::Response::Error("ERR " + codec->ProtocolError()), out);
    WriteAll(task->fd, *out);
    return false;
  }

  static void ConnectionRoutine(Task* task) {
    co_enable_hook_sys();
    std::stack<Task*>& idle_tasks = IdleTasks();

    char buffer[16 * 1024];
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
      for (;;) {
        const ssize_t ret = read(task->fd, buffer, sizeof(buffer));
        if (ret > 0) {
          if (!codec.AppendBytes(std::string_view(buffer, static_cast<std::size_t>(ret)))) {
            std::string out;
            protocol::PackResponse(
                protocol::Response::Error("ERR " + codec.ProtocolError()), &out);
            WriteAll(task->fd, out);
            CloseTask(task);
            break;
          }

          std::string out;
          if (!ProcessInput(task, &codec, &out) ||
              (!out.empty() && !WriteAll(task->fd, out))) {
            CloseTask(task);
            break;
          }
          continue;
        }

        if (ret < 0 && errno == EINTR) continue;
        if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          pollfd pfd{task->fd, POLLIN | POLLERR | POLLHUP, 0};
          if (co_poll(&pfd, 1, -1) > 0) continue;
        }

        CloseTask(task);
        break;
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
        task = new Task{nullptr, fd, engine_, dispatcher_, config_,
                        slave_replicator_, master_replicator_};
        task->coroutine = co_create([task]() { ConnectionRoutine(task); });
        if (task->coroutine == nullptr) {
          close(fd);
          delete task;
          continue;
        }
        ++created_coroutines_;
      }
      co_resume(task->coroutine);
    }
  }

  static void ReapFdsRoutine(Worker* worker) {
    co_enable_hook_sys();
    for (;;) {
      worker->ReapFds();
      poll(nullptr, 0, 1);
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
  std::mutex mutex_;
  std::list<int> pending_fds_;
  std::atomic<bool> has_pending_fds_{false};
};

void AcceptRoutine(int listen_fd, std::vector<std::unique_ptr<Worker>>* workers) {
  co_enable_hook_sys();
  std::size_t next_worker = 0;
  for (;;) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    const int fd = co_accept(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len);
    if (fd < 0) {
      pollfd pfd{listen_fd, POLLIN | POLLERR | POLLHUP, 0};
      co_poll(&pfd, 1, 1000);
      continue;
    }
    if (conn_util::SetNonBlocking(fd) != 0) {
      close(fd);
      continue;
    }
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
    workers.push_back(std::make_unique<Worker>(
        i, &config_, engine_, &dispatcher_, slave_replicator_, master_replicator_));
    Worker* worker = workers.back().get();
    const int coroutine_count = config_.coroutine_count_per_worker;
    std::thread([worker, coroutine_count]() { worker->Run(coroutine_count); }).detach();
  }

  Coroutine* accept_coroutine =
      co_create([listen_fd, &workers]() { AcceptRoutine(listen_fd, &workers); });
  co_resume(accept_coroutine);

  ThreadWorker main_worker(-1);
  main_worker.run_loop();
  return 0;
}

}  // namespace net
