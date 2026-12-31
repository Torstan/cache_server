#include "repl/replication_link.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/safety_annotations.h"
#include "conn_util/endpoint.h"
#include "protocol/resp_codec.h"
#include "repl/repl_frame.h"

namespace repl {
namespace {

struct ScopedFd {
  int fd = -1;
  ~ScopedFd() {
    if (fd >= 0) close(fd);
  }
};

constexpr int kIoStepTimeoutMs = 5000;
constexpr auto kSendHelloTimeout = std::chrono::seconds(10);
constexpr auto kFrameProgressTimeout = std::chrono::seconds(10);

bool WaitSocketReady(int fd, short events, std::chrono::steady_clock::time_point deadline,
                     bool fail_on_hup) {
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return false;
    const auto remaining_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    if (remaining_ms <= 0) return false;
    const int wait_ms = static_cast<int>(std::min<std::int64_t>(kIoStepTimeoutMs, remaining_ms));
    pollfd pfd{fd, events, 0};
    const int prc = poll(&pfd, 1, wait_ms);
    if (prc < 0 && errno == EINTR) continue;
    if (prc <= 0) return false;
    const unsigned short fatal_mask =
        fail_on_hup ? static_cast<unsigned short>(POLLERR | POLLHUP | POLLNVAL)
                    : static_cast<unsigned short>(POLLERR | POLLNVAL);
    if ((static_cast<unsigned short>(pfd.revents) & fatal_mask) != 0) return false;
    return true;
  }
}

}  // namespace

bool PollReplicaOnce(const std::string& master_host, std::uint16_t master_port,
                     const std::string& replica_id, SlaveReplicator* slave) {
  if (slave == nullptr || master_port == 0) return false;

  conn_util::Endpoint endpoint(master_host, master_port);
  sockaddr_in addr;
  if (!endpoint.toSockAddr(&addr)) return false;

  ScopedFd sock{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
  if (sock.fd < 0) return false;

  const int flags = fcntl(sock.fd, F_GETFL, 0);
  const int nonblock_flags =
      static_cast<int>(static_cast<unsigned int>(flags) | static_cast<unsigned int>(O_NONBLOCK));
  if (flags < 0 || fcntl(sock.fd, F_SETFL, nonblock_flags) != 0) return false;

  if (connect(sock.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    if (errno != EINPROGRESS && errno != EINTR) return false;
    pollfd pending{sock.fd, POLLOUT, 0};
    int prc = 0;
    do {
      prc = poll(&pending, 1, 5000);
    } while (prc < 0 && errno == EINTR);
    int error = 0;
    socklen_t error_size = sizeof(error);
    if (prc <= 0 || getsockopt(sock.fd, SOL_SOCKET, SO_ERROR, &error, &error_size) != 0 ||
        error != 0) {
      return false;
    }
  }
  if (fcntl(sock.fd, F_SETFL, flags) != 0) return false;

  const std::string hello = EncodeFrame(
      Frame::Hello(replica_id, kProtocolVersion, slave->CurrentSessionId(), slave->Positions()));
  timeval timeout{5, 0};
  setsockopt(sock.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(sock.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  const auto hello_deadline = std::chrono::steady_clock::now() + kSendHelloTimeout;
  for (std::size_t sent = 0; sent < hello.size();) {
    if (!WaitSocketReady(sock.fd, POLLOUT, hello_deadline, true)) return false;
    const ssize_t n = write(sock.fd, hello.data() + sent, hello.size() - sent);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    sent += static_cast<std::size_t>(n);
  }

  constexpr std::size_t kMaxReplStreamBytes = std::size_t{256} * 1024 * 1024;
  protocol::RespCodec codec(kMaxReplStreamBytes, kMaxReplStreamBytes, kMaxReplStreamBytes / 6);
  CACHE_UNINITIALIZED char buffer[64 * 1024];
  std::vector<std::string_view> args;
  bool started = false;
  auto frame_deadline = std::chrono::steady_clock::now() + kFrameProgressTimeout;
  for (;;) {
    if (!WaitSocketReady(sock.fd, POLLIN, frame_deadline, false)) return false;
    const ssize_t n = read(sock.fd, buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    if (!codec.AppendBytes(std::string_view(buffer, static_cast<std::size_t>(n)))) {
      return false;
    }
    while (codec.NextCommandViews(&args)) {
      auto frame = DecodeFrame(args);
      if (!frame || (!started && frame->subcmd != Subcmd::kBegin) ||
          (started && frame->subcmd == Subcmd::kBegin)) {
        return false;
      }
      started = true;
      const bool done = frame->subcmd == Subcmd::kDone;
      if (!slave->EnqueueFrame(*frame)) return false;
      if (done) return true;
      frame_deadline = std::chrono::steady_clock::now() + kFrameProgressTimeout;
    }
    if (codec.HasProtocolError()) return false;
    codec.Compact();
  }
}

}  // namespace repl
