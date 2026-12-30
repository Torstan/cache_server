#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "cache/cache_engine.h"
#include "command/command_dispatcher.h"
#include "repl/master_replicator.h"
#include "repl/slave_replicator.h"

namespace net {

enum class ServerRole : std::uint8_t { kMaster, kReplica };

struct ServerConfig {
  std::string host = "127.0.0.1";
  std::uint16_t port = 6399;
  int worker_count = 2;
  int coroutine_count_per_worker = 1024;
  ServerRole role = ServerRole::kMaster;
  bool replica_reads = false;
  int busy_poll_us = 0;
  bool pin_cores = false;
};

class Server {
 public:
  Server(ServerConfig config, cache::CacheEngine* engine,
         repl::SlaveReplicator* slave_replicator = nullptr,
         repl::MasterReplicator* master_replicator = nullptr);

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;
  Server(Server&&) = delete;
  Server& operator=(Server&&) = delete;

  int Run();
  // Signals Run() to stop accepting connections, drain/join worker and
  // replication threads, and return cleanly. Safe to call from any thread.
  void RequestStop() noexcept;
  // Returns the listening TCP port once Run() has bound the socket, or 0.
  std::uint16_t BoundPort() const noexcept;

 private:
  ServerConfig config_;
  cache::CacheEngine* engine_;
  command::CommandDispatcher dispatcher_;
  repl::SlaveReplicator* slave_replicator_ = nullptr;
  repl::MasterReplicator* master_replicator_ = nullptr;
  std::atomic<bool> stop_requested_{false};
  std::atomic<std::uint16_t> bound_port_{0};
};

}  // namespace net
