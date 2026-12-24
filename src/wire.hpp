// The local link into a recorder. A fake exchange or a live bridge connects here
// and sends each exchange message, untouched, behind a 32-byte header.
#pragma once
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <map>

#include "log.hpp"

namespace flux {
struct Wire {
  u32 len;
  u16 stream;
  Kind kind;
  u8 fmt;
  i64 sent;
  u64 src;
  u32 crc;   // Of the payload.
  u32 head;  // CRC of the 28 bytes above. A damaged length must be caught before it is waited for.
};
static_assert(sizeof(Wire) == 32);
inline u32 head_crc(const Wire& w) { return crc32(&w, offsetof(Wire, head)); }

inline sockaddr_in local(int port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(u16(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // Never reachable from outside.
  return a;
}
// Opens one end of the link, or returns -1. A number means a TCP port. Anything
// with a slash is a Unix socket: the same calls, but the kernel hands the bytes
// straight to the other program instead of putting them through its network
// code. About 1 us instead of 9, so use a path when both ends are on one machine.
inline int open_link(const std::string& where, bool serve) {
  const bool path = where.find('/') != std::string::npos;
  sockaddr_in net = local(path ? 0 : std::stoi(where));
  sockaddr_un file{};
  file.sun_family = AF_UNIX;
  if (path && where.size() >= sizeof file.sun_path) fail("socket path too long");
  if (path) where.copy(file.sun_path, where.size());
  auto at = path ? reinterpret_cast<sockaddr*>(&file) : reinterpret_cast<sockaddr*>(&net);
  const socklen_t size = path ? sizeof file : sizeof net;
  int fd = socket(at->sa_family, SOCK_STREAM, 0), one = 1;
  if (serve) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  if (serve && path) unlink(where.c_str());  // Left behind by a killed run.
  if (serve ? bind(fd, at, size) || listen(fd, 8) : connect(fd, at, size)) close(fd), fd = -1;
  return fd;
}
inline void tune(int fd) {
  int one = 1, size = 4 << 20;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

inline volatile std::sig_atomic_t stopping = 0;
inline void stop_on_signals() {
  signal(SIGTERM, [](int) { stopping = 1; });
  signal(SIGINT, [](int) { stopping = 1; });
  signal(SIGPIPE, SIG_IGN);
}

// --name value pairs. Unknown names are an error, not a silent default.
class Args {
  std::map<std::string, std::string> v_;

 public:
  Args(int n, char** a, std::map<std::string, std::string> defaults) : v_(std::move(defaults)) {
    for (int i = 1; i < n; i += 2) {
      std::string k = a[i];
      if (!k.starts_with("--") || !v_.contains(k.substr(2)) || i + 1 == n) {
        fprintf(stderr, "bad option %s. Options:", a[i]);
        for (auto& [name, d] : v_) fprintf(stderr, " --%s %s", name.c_str(), d.empty() ? "VALUE" : d.c_str());
        fprintf(stderr, "\n");
        exit(2);
      }
      v_[k.substr(2)] = a[i + 1];
    }
  }
  const std::string& str(const std::string& k) const { return v_.at(k); }
  i64 num(const std::string& k) const { return std::stoll(v_.at(k)); }
};
}  // namespace flux
