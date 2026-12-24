// The local link into a recorder. A fake exchange or a live bridge connects here
// and sends each exchange message, untouched, behind a 32-byte header.
#pragma once
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>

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
