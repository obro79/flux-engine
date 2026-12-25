// The local link into a recorder. A fake exchange or a live bridge connects here
// and sends each exchange message, untouched, behind a 32-byte header.
#pragma once
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <atomic>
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
  if (port != u16(port)) errno = 0, fail("a port is at most 65535, not " + std::to_string(port));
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
// Never waits long: a program that is stopped does not answer, and a recorder
// stuck here could not even say that it is alive.
inline int open_link(const std::string& where, bool serve) {
  const bool path = where.find('/') != std::string::npos;
  if (!path && (where.empty() || where.find_first_not_of("0123456789") != std::string::npos))
    errno = 0, fail("--port is a number, or a path with a slash in it, not \"" + where + "\"");
  sockaddr_in net = local(path ? 0 : std::stoi(where));
  sockaddr_un file{};
  file.sun_family = AF_UNIX;
  if (path && where.size() >= sizeof file.sun_path) errno = 0, fail("socket path too long");
  if (path) where.copy(file.sun_path, where.size());
  auto at = path ? reinterpret_cast<sockaddr*>(&file) : reinterpret_cast<sockaddr*>(&net);
  const socklen_t size = path ? sizeof file : sizeof net;
  if (struct stat s; serve && path && !lstat(where.c_str(), &s)) {
    if (!S_ISSOCK(s.st_mode)) errno = 0, fail(where + " exists and is not a socket");
    if (int other = open_link(where, false); other >= 0) return close(other), errno = EADDRINUSE, -1;
    unlink(where.c_str());  // Left behind by a killed run.
  }
  int fd = socket(at->sa_family, SOCK_STREAM, 0), one = 1;
  if (serve) {
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, at, size) || listen(fd, 8)) close(fd), fd = -1;
    return fd;
  }
  fcntl(fd, F_SETFL, O_NONBLOCK);
  pollfd p{fd, POLLOUT, 0};
  int bad = 0;
  socklen_t n = sizeof bad;
  if (connect(fd, at, size) &&
      (errno != EINPROGRESS || poll(&p, 1, 20) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &bad, &n) || bad))
    close(fd), fd = -1;
  return fd;
}
inline void tune(int fd) {
  int one = 1, size = 4 << 20;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

inline std::atomic<bool> stopping = false;  // A signal may arrive on any thread.
static_assert(std::atomic<bool>::is_always_lock_free);
inline void stop_on_signals() {
  signal(SIGTERM, [](int) { stopping = true; });
  signal(SIGINT, [](int) { stopping = true; });
  signal(SIGPIPE, SIG_IGN);
}

// --name value pairs. Unknown names are an error, not a silent default. So is
// anything but yes or no where that is the choice.
class Args {
  std::map<std::string, std::string> v_;

 public:
  Args(int n, char** a, std::map<std::string, std::string> defaults) : v_(std::move(defaults)) {
    for (int i = 1; i < n; i += 2) {
      std::string k = a[i], v = i + 1 < n ? a[i + 1] : "";
      auto is_yes_no = [](const std::string& x) { return x == "yes" || x == "no"; };
      if (!k.starts_with("--") || !v_.contains(k.substr(2)) || i + 1 == n || (is_yes_no(v_[k.substr(2)]) && !is_yes_no(v))) {
        fprintf(stderr, "bad option %s %s. Options:", a[i], v.c_str());
        for (auto& [name, d] : v_) fprintf(stderr, " --%s %s", name.c_str(), d.empty() ? "VALUE" : d.c_str());
        fprintf(stderr, "\n");
        exit(2);
      }
      v_[k.substr(2)] = v;
    }
  }
  const std::string& str(const std::string& k) const { return v_.at(k); }
  i64 num(const std::string& k) const { return std::stoll(v_.at(k)); }
  bool yes(const std::string& k) const { return v_.at(k) == "yes"; }
};
}  // namespace flux
