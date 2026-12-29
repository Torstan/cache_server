#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "cache/cache_engine.h"
#include "common/parse_utils.h"
#include "common/time.h"
#include "conn_util/endpoint.h"
#include "expire/expire_sweeper.h"
#include "net/server.h"
#include "repl/master_replicator.h"
#include "repl/replication_link.h"
#include "repl/slave_replicator.h"

namespace {

int ParseCliInt(const char* text) {
  char* end = nullptr;
  const long value = std::strtol(text, &end, 10);
  if (end == text) return 0;
  return static_cast<int>(value);
}

}  // namespace

int main(int argc, char** argv) {
  signal(SIGPIPE, SIG_IGN);

  net::ServerConfig config;
  if (argc >= 2) {
    config.port = static_cast<std::uint16_t>(ParseCliInt(argv[1]));
  }
  if (argc >= 3) {
    config.worker_count = ParseCliInt(argv[2]);
  }
  if (argc >= 4) {
    config.coroutine_count_per_worker = ParseCliInt(argv[3]);
  }

  for (int i = 4; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--replica") {
      config.role = net::ServerRole::kReplica;
    } else if (arg == "--replica-reads") {
      config.replica_reads = true;
    } else if (arg.rfind("--master=", 0) == 0) {
      std::string value(arg.substr(9));
      conn_util::Endpoint endpoint;
      if (conn_util::Endpoint::parse(value, &endpoint)) {
        config.master_host = endpoint.host();
        config.master_port = endpoint.port();
      }
    } else if (arg.rfind("--binlog-budget=", 0) == 0) {
      std::int64_t bytes = 0;
      if (!common::ParseInt64(arg.substr(16), &bytes) || bytes < 0) return 2;
      config.binlog_budget_bytes = static_cast<std::size_t>(bytes);
    } else if (arg.rfind("--replica-id=", 0) == 0) {
      config.replica_id = std::string(arg.substr(13));
    } else if (arg == "--coalesce") {
      config.enable_coalesce = true;
    } else if (arg == "--no-coalesce") {
      config.enable_coalesce = false;
    } else if (arg == "--pin-cores") {
      config.pin_cores = true;
    } else if (arg.rfind("--busy-poll-us=", 0) == 0) {
      std::int64_t us = 0;
      if (!common::ParseInt64(arg.substr(15), &us) || us < 0 || us > 10'000) return 2;
      config.busy_poll_us = static_cast<int>(us);
    } else if (arg == "--low-latency") {
      config.enable_coalesce = false;
      config.pin_cores = true;
    }
  }

  if (config.replica_id.empty())
    config.replica_id = config.host + ":" + std::to_string(config.port);
  cache::CacheEngine engine;
  std::unique_ptr<repl::SlaveReplicator> slave;
  if (config.role == net::ServerRole::kReplica) {
    slave = std::make_unique<repl::SlaveReplicator>(&engine);
  }
  std::unique_ptr<repl::MasterReplicator> master;
  std::atomic<bool> stopping{false};
  std::thread background;
  if (config.role == net::ServerRole::kMaster) {
    master = std::make_unique<repl::MasterReplicator>(&engine);
    master->SetGlobalBinlogBudget(config.binlog_budget_bytes);
    background = std::thread([&engine, &stopping, master_ptr = master.get()]() {
      expire::ExpireSweeper sweeper(&engine, 1000);
      unsigned ticks = 0;
      while (!stopping.load(std::memory_order_relaxed)) {
        engine.ReclaimStep();
        if (ticks % 5 == 0 && engine.HasAnyExpiringKeys()) {
          sweeper.SweepOnce(common::NowMicros());
        }
        if (++ticks == 500) {
          master_ptr->Maintain();
          ticks = 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    });
  }

  if (config.role == net::ServerRole::kReplica && slave != nullptr) {
    background = std::thread([&config, &engine, &stopping, slave_ptr = slave.get()]() {
      while (!stopping.load()) {
        repl::PollReplicaOnce(config.master_host, config.master_port, config.replica_id, slave_ptr);
        engine.TryReclaim();
        sleep(1);
      }
    });
  }

  net::Server server(config, &engine, slave.get(), master.get());
  const int result = server.Run();
  stopping.store(true);
  if (background.joinable()) background.join();
  return result;
}
