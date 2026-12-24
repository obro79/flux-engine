// Sockets for the exchange and its clients. Everything stays on this machine:
// connections are to 127.0.0.1, and multicast uses the loopback interface with a
// time to live of 0, which no network card will carry.
#pragma once
#include <functional>
#include <memory>

#include "node.hpp"
#include "shared.hpp"
#include "wire.hpp"

namespace flux {
// now_ns() moves in steps of a microsecond on macOS. This one moves in 41 ns
// steps there, and is likewise shared by every process on the machine.
inline i64 fine_ns() {
  timespec t;
#if defined(__APPLE__)
  clock_gettime(CLOCK_UPTIME_RAW, &t);
#else
  clock_gettime(CLOCK_MONOTONIC, &t);
#endif
  return i64(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
}

inline sockaddr_in group(int line, int port) {  // The A line and the B line are two groups.
  sockaddr_in a = local(port);
  a.sin_addr.s_addr = htonl(0xEFC00701 + u32(line));  // 239.192.7.1 and 239.192.7.2, kept for private use.
  return a;
}
inline int multicast_sender() {
  int fd = socket(AF_INET, SOCK_DGRAM, 0), size = 4 << 20;
  in_addr on{htonl(INADDR_LOOPBACK)};
  u8 far = 0, loop = 1;
  if (fd < 0 || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &on, sizeof on) || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &far, sizeof far) ||
      setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop))
    fail("open multicast");
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
  fcntl(fd, F_SETFL, O_NONBLOCK);
  return fd;
}
inline int multicast_receiver(int line, int port) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0), one = 1, size = 4 << 20;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);  // Any number of clients may listen.
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
  auto at = group(line, port);
  ip_mreq join{at.sin_addr, {htonl(INADDR_LOOPBACK)}};
  if (bind(fd, reinterpret_cast<sockaddr*>(&at), sizeof at) || setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &join, sizeof join)) fail("join multicast");
  fcntl(fd, F_SETFL, O_NONBLOCK);
  return fd;
}

// How many bytes the message at the front takes, or 0 to wait for more of it.
// Throws if it makes no sense, which ends the connection.
using Framing = size_t (*)(const char*, size_t);

// One non-blocking connection with whole messages in and bytes out.
class Pipe {
  int fd_;
  std::vector<char> in_ = std::vector<char>(1 << 16);
  size_t have_ = 0, sent_ = 0;
  std::string out_;

 public:
  explicit Pipe(int fd) : fd_(fd) { tune(fd); }
  Pipe(const Pipe&) = delete;
  ~Pipe() { close(fd_); }
  int fd() const { return fd_; }
  bool waiting() const { return sent_ < out_.size(); }
  size_t backlog() const { return out_.size() - sent_; }
  void put(std::string_view m) { out_.append(m); }
  // Both return false when the connection is finished.
  bool flush() {
    while (waiting()) {
      ssize_t n = ::send(fd_, out_.data() + sent_, out_.size() - sent_, 0);
      if (n < 0) return errno == EAGAIN || errno == EINTR;
      sent_ += size_t(n);
    }
    out_.clear(), sent_ = 0;
    return true;
  }
  template <class F>
  bool read(Framing framing, F&& on_message) {
    ssize_t n = recv(fd_, in_.data() + have_, in_.size() - have_, 0);
    if (n == 0) return false;
    if (n < 0) return errno == EAGAIN || errno == EINTR;
    have_ += size_t(n);
    size_t at = 0;
    try {
      while (size_t size = framing(in_.data() + at, have_ - at)) {
        if (have_ - at < size) {
          if (in_.size() < size) in_.resize(size * 2);
          break;
        }
        on_message(std::string_view(in_.data() + at, size));
        at += size;
      }
    } catch (const std::invalid_argument&) {
      return false;
    }
    memmove(in_.data(), in_.data() + at, have_ - at);
    have_ -= at;
    return true;
  }
};

// The listening end of a service. Every connection gets a number that is never
// used again, so a late reply cannot reach whoever connects next.
class Door {
  int fd_;
  Framing framing_;
  size_t limit_;
  NodeId next_ = 16;
  std::map<NodeId, std::unique_ptr<Pipe>> open_;
  std::vector<pollfd> polls_;

 public:
  u64 kicked = 0;
  Door(int port, Framing framing, size_t limit) : fd_(socket(AF_INET, SOCK_STREAM, 0)), framing_(framing), limit_(limit) {
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    auto at = local(port);
    if (bind(fd_, reinterpret_cast<sockaddr*>(&at), sizeof at) || listen(fd_, 64)) fail("listen");
    fcntl(fd_, F_SETFL, O_NONBLOCK);
  }
  ~Door() { close(fd_); }
  void send(NodeId to, std::string_view m) {
    if (auto i = open_.find(to); i != open_.end()) i->second->put(m);
  }
  // Waits up to `ms`, then handles everything that has arrived.
  void serve(int ms, const std::function<void(NodeId, std::string_view)>& on_message) {
    polls_.assign(1, {fd_, POLLIN, 0});
    for (auto& [id, p] : open_) polls_.push_back({p->fd(), short(p->waiting() ? POLLIN | POLLOUT : POLLIN), 0});
    if (poll(polls_.data(), nfds_t(polls_.size()), ms) <= 0) return;
    size_t k = 1;
    for (auto i = open_.begin(); i != open_.end(); k++) {
      bool ok = !(polls_[k].revents & ~POLLOUT) || i->second->read(framing_, [&](std::string_view m) { on_message(i->first, m); });
      i = ok ? std::next(i) : open_.erase(i);
    }
    if (polls_[0].revents)
      if (int fd = accept(fd_, nullptr, nullptr); fd >= 0) open_.emplace(next_++, std::make_unique<Pipe>(fd));
  }
  // A client too slow to read its messages is cut off. It can come back and ask
  // for what it missed. Nobody waits for it.
  void flush() {
    for (auto i = open_.begin(); i != open_.end();) {
      bool ok = !i->second->waiting() || i->second->flush();
      if (ok && i->second->backlog() > limit_) ok = false, kicked++;
      i = ok ? std::next(i) : open_.erase(i);
    }
  }
};
}  // namespace flux
