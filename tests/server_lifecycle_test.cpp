#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#include "cache/cache_engine.h"
#include "net/server.h"
#include "repl/master_replicator.h"
#include "repl/repl_frame.h"
#include "repl/replication_link.h"
#include "repl/slave_replicator.h"

namespace {

int ConnectLocal(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

bool SendAll(int fd, std::string_view data) {
  std::size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
    if (n <= 0) return false;
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

std::string RecvSome(int fd, std::size_t expected_min) {
  std::string out;
  char buf[256];
  while (out.size() < expected_min) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    out.append(buf, static_cast<std::size_t>(n));
  }
  return out;
}

void Fail(std::string_view msg) {
  std::cerr << "[FAIL] server_lifecycle_test: " << msg << "\n";
  std::exit(1);
}

}  // namespace

int main() {
  cache::CacheEngine master_engine;
  repl::MasterReplicator master(&master_engine);

  net::ServerConfig config;
  config.host = "127.0.0.1";
  config.port = 0;
  config.worker_count = 2;
  config.coroutine_count_per_worker = 4;
  config.role = net::ServerRole::kMaster;

  net::Server server(config, &master_engine, nullptr, &master);
  std::atomic<int> run_rc{-1};
  std::thread server_thread([&]() { run_rc.store(server.Run(), std::memory_order_release); });

  std::uint16_t port = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    port = server.BoundPort();
    if (port != 0) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (port == 0) Fail("server failed to bind ephemeral port");

  // 1. Exercise client connections (including one left open across shutdown).
  const int c1 = ConnectLocal(port);
  const int c2 = ConnectLocal(port);
  if (c1 < 0 || c2 < 0) Fail("failed to connect to server");

  if (!SendAll(c1, "*3\r\n$3\r\nSET\r\n$3\r\nfoo\r\n$3\r\nbar\r\n")) Fail("send SET failed");
  if (RecvSome(c1, 5) != "+OK\r\n") Fail("unexpected SET reply");

  if (!SendAll(c2, "*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n")) Fail("send GET failed");
  if (RecvSome(c2, 9) != "$3\r\nbar\r\n") Fail("unexpected GET reply");

  // 2. Exercise ReplicationWorker handoff on a real TCP connection.
  cache::CacheEngine replica_engine;
  repl::SlaveReplicator replica(&replica_engine);
  if (!repl::PollReplicaOnce("127.0.0.1", port, "lifecycle-rep", &replica)) {
    Fail("PollReplicaOnce failed against running server");
  }

  // Keep c1 open while requesting stop so Worker must cancel an active waitRead.
  ::close(c2);
  server.RequestStop();
  server_thread.join();
  ::close(c1);

  if (run_rc.load(std::memory_order_acquire) != 0) {
    Fail("Server::Run() did not return 0 on clean shutdown");
  }
  if (server.BoundPort() != 0) {
    Fail("BoundPort() was not reset after shutdown");
  }

  std::cout << "server_lifecycle_test: PASS\n";
  return 0;
}
