#include "repl/replication_link.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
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
  for (std::size_t sent = 0; sent < hello.size();) {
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
  for (;;) {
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
    }
    if (codec.HasProtocolError()) return false;
    codec.Compact();
  }
}

}  // namespace repl
