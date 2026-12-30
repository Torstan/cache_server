#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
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

bool StripPrefix(std::string_view text, std::string_view prefix, std::string_view* rest) noexcept {
  if (!text.starts_with(prefix)) return false;
  text.remove_prefix(prefix.size());
  *rest = text;
  return true;
}

bool ParseCliIntInRange(std::string_view text, std::int64_t min_val, std::int64_t max_val,
                        std::int64_t* out) noexcept {
  std::int64_t value = 0;
  if (!common::ParseInt64(text, &value) || value < min_val || value > max_val) {
    return false;
  }
  *out = value;
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  signal(SIGPIPE, SIG_IGN);

  net::ServerConfig config;
  std::string master_host = "127.0.0.1";
  std::uint16_t master_port = 0;
  std::string replica_id;
  std::size_t binlog_budget_bytes = std::size_t{64} * 1024 * 1024;
  if (argc >= 2) {
    std::int64_t port = 0;
    if (!ParseCliIntInRange(argv[1], 0, std::numeric_limits<std::uint16_t>::max(), &port)) {
      std::fprintf(stderr, "invalid port '%s': expected integer in [0, 65535]\n", argv[1]);
      return 2;
    }
    config.port = static_cast<std::uint16_t>(port);
  }
  if (argc >= 3) {
    std::int64_t workers = 0;
    if (!ParseCliIntInRange(argv[2], 1, std::numeric_limits<int>::max(), &workers)) {
      std::fprintf(stderr, "invalid worker count '%s': expected integer >= 1\n", argv[2]);
      return 2;
    }
    config.worker_count = static_cast<int>(workers);
  }
  if (argc >= 4) {
    std::int64_t coros = 0;
    if (!ParseCliIntInRange(argv[3], 1, std::numeric_limits<int>::max(), &coros)) {
      std::fprintf(stderr, "invalid coroutine count '%s': expected integer >= 1\n", argv[3]);
      return 2;
    }
    config.coroutine_count_per_worker = static_cast<int>(coros);
  }

  for (int i = 4; i < argc; ++i) {
    std::string_view arg(argv[i]);
    std::string_view rest;
    if (arg == "--replica") {
      config.role = net::ServerRole::kReplica;
    } else if (arg == "--replica-reads") {
      config.replica_reads = true;
    } else if (StripPrefix(arg, "--master=", &rest)) {
      std::string value(rest);
      conn_util::Endpoint endpoint;
      if (conn_util::Endpoint::parse(value, &endpoint)) {
        master_host = endpoint.host();
        master_port = endpoint.port();
      }
    } else if (StripPrefix(arg, "--binlog-budget=", &rest)) {
      std::int64_t bytes = 0;
      if (!common::ParseInt64(rest, &bytes) || bytes < 0) return 2;
      binlog_budget_bytes = static_cast<std::size_t>(bytes);
    } else if (StripPrefix(arg, "--replica-id=", &rest)) {
      replica_id = std::string(rest);
    } else if (arg == "--pin-cores") {
      config.pin_cores = true;
    } else if (StripPrefix(arg, "--busy-poll-us=", &rest)) {
      std::int64_t us = 0;
      if (!common::ParseInt64(rest, &us) || us < 0 || us > 10'000) return 2;
      config.busy_poll_us = static_cast<int>(us);
    }
  }

  if (replica_id.empty()) replica_id = config.host + ":" + std::to_string(config.port);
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
    master->SetGlobalBinlogBudget(binlog_budget_bytes);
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
    background = std::thread(
        [&master_host, master_port, &replica_id, &engine, &stopping, slave_ptr = slave.get()]() {
          while (!stopping.load()) {
            repl::PollReplicaOnce(master_host, master_port, replica_id, slave_ptr);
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
