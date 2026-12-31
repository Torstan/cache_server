#include <signal.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "cache/cache_engine.h"
#include "common/checked_int.h"
#include "common/parse_utils.h"
#include "common/time.h"
#include "conn_util/endpoint.h"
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

template <common::NonBoolIntegral T>
bool ParseCliInt(std::string_view text, T min_val, T* out) noexcept {
  std::int64_t value = 0;
  if (!common::ParseInt64(text, &value) || !std::in_range<T>(value)) {
    return false;
  }
  const auto typed = static_cast<T>(value);
  if (typed < min_val) return false;
  *out = typed;
  return true;
}

class BackgroundLoop {
 public:
  BackgroundLoop() = default;
  BackgroundLoop(const BackgroundLoop&) = delete;
  BackgroundLoop& operator=(const BackgroundLoop&) = delete;
  ~BackgroundLoop() { Stop(); }

  template <typename Fn>
  void Start(Fn&& fn) {
    thread_ = std::thread(std::forward<Fn>(fn), this);
  }

  void Stop() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      stopped_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
  }

  bool StopRequested() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stopped_;
  }

  template <typename Duration>
  void SleepFor(Duration duration) {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, duration, [this] { return stopped_; });
  }

 private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  bool stopped_ = false;
  std::thread thread_;
};

}  // namespace

int main(int argc, char** argv) {
  signal(SIGPIPE, SIG_IGN);

  net::ServerConfig config;
  std::string master_host = "127.0.0.1";
  std::uint16_t master_port = 0;
  std::string replica_id;
  std::size_t binlog_budget_bytes = std::size_t{64} * 1024 * 1024;
  if (argc >= 2) {
    if (!ParseCliInt<std::uint16_t>(argv[1], 0, &config.port)) {
      std::fprintf(stderr, "invalid port '%s': expected integer in [0, 65535]\n", argv[1]);
      return 2;
    }
  }
  if (argc >= 3) {
    if (!ParseCliInt<int>(argv[2], 1, &config.worker_count)) {
      std::fprintf(stderr, "invalid worker count '%s': expected integer >= 1\n", argv[2]);
      return 2;
    }
  }
  if (argc >= 4) {
    if (!ParseCliInt<int>(argv[3], 1, &config.coroutine_count_per_worker)) {
      std::fprintf(stderr, "invalid coroutine count '%s': expected integer >= 1\n", argv[3]);
      return 2;
    }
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
      sockaddr_in addr{};
      if (!conn_util::Endpoint::parse(value, &endpoint) || !endpoint.toSockAddr(&addr)) {
        std::fprintf(stderr, "invalid --master '%s': expected <ipv4>:<port>\n", value.c_str());
        return 2;
      }
      master_host = endpoint.host();
      master_port = endpoint.port();
    } else if (StripPrefix(arg, "--binlog-budget=", &rest)) {
      if (!ParseCliInt<std::size_t>(rest, 0, &binlog_budget_bytes)) {
        std::fprintf(stderr, "invalid --binlog-budget in '%s': expected integer >= 0\n", argv[i]);
        return 2;
      }
    } else if (StripPrefix(arg, "--replica-id=", &rest)) {
      replica_id = std::string(rest);
    } else if (arg == "--pin-cores") {
      config.pin_cores = true;
    } else if (StripPrefix(arg, "--busy-poll-us=", &rest)) {
      int us = 0;
      if (!ParseCliInt<int>(rest, 0, &us) || us > 10'000) {
        std::fprintf(stderr, "invalid --busy-poll-us in '%s': expected integer in [0, 10000]\n",
                     argv[i]);
        return 2;
      }
      config.busy_poll_us = us;
    } else {
      std::fprintf(stderr, "unknown option '%s'\n", argv[i]);
      return 2;
    }
  }

  if (replica_id.empty()) replica_id = config.host + ":" + std::to_string(config.port);
  cache::CacheEngine engine;
  std::unique_ptr<repl::SlaveReplicator> slave;
  if (config.role == net::ServerRole::kReplica) {
    slave = std::make_unique<repl::SlaveReplicator>(&engine);
  }
  std::unique_ptr<repl::MasterReplicator> master;
  BackgroundLoop background;
  if (config.role == net::ServerRole::kMaster) {
    master = std::make_unique<repl::MasterReplicator>(&engine);
    master->SetGlobalBinlogBudget(binlog_budget_bytes);
    background.Start([&engine, master_ptr = master.get()](BackgroundLoop* loop) {
      unsigned ticks = 0;
      while (!loop->StopRequested()) {
        engine.ReclaimStep();
        if (ticks % 5 == 0 && engine.HasAnyExpiringKeys()) {
          engine.SweepExpiredSlots(1000, common::NowMicros());
        }
        if (++ticks == 500) {
          master_ptr->Maintain();
          ticks = 0;
        }
        loop->SleepFor(std::chrono::milliseconds(2));
      }
    });
  }

  if (config.role == net::ServerRole::kReplica && slave != nullptr) {
    background.Start([&master_host, master_port, &replica_id, &engine,
                      slave_ptr = slave.get()](BackgroundLoop* loop) {
      while (!loop->StopRequested()) {
        repl::PollReplicaOnce(master_host, master_port, replica_id, slave_ptr);
        engine.TryReclaim();
        loop->SleepFor(std::chrono::seconds(1));
      }
    });
  }

  net::Server server(config, &engine, slave.get(), master.get());
  const int result = server.Run();
  background.Stop();
  return result;
}
