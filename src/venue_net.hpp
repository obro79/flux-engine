// Sockets for the exchange and its clients. Everything stays on this machine:
// connections are to 127.0.0.1, and multicast uses the loopback interface with a
// time to live of 0, which no network card will carry.
#pragma once
#include <sys/resource.h>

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

// macOS gives a program 256 open files unless it asks for more, and a log that
// can not open its next file ends the exchange.
inline void need_files(rlim_t n) {
  rlimit now;
  if (getrlimit(RLIMIT_NOFILE, &now)) fail("read the limit on open files");
  if (now.rlim_cur >= n) return;
  now.rlim_cur = n;
  if (setrlimit(RLIMIT_NOFILE, &now)) fail("may not open " + std::to_string(n) + " files");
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
  size_t at_ = 0, have_ = 0, sent_ = 0;  // in_[at_, have_) has arrived and is not used yet.
  std::string out_;

 public:
  bool more = false;      // Whole messages may be waiting in in_.
  i64 since = fine_ns();  // When it last said something, or was first owed what it has not read yet.

  explicit Pipe(int fd) : fd_(fd) { tune(fd); }
  Pipe(const Pipe&) = delete;
  ~Pipe() { close(fd_); }
  int fd() const { return fd_; }
  size_t held() const { return out_.size(); }  // 0 once everything is sent.
  void put(std::string_view m) {
    if (out_.empty()) since = fine_ns();
    out_.append(m);
  }
  // Both return false when the connection is finished.
  bool flush() {
    while (sent_ < out_.size()) {
      ssize_t n = ::send(fd_, out_.data() + sent_, out_.size() - sent_, 0);
      if (n < 0) {
        bool later = errno == EAGAIN || errno == EINTR || errno == ENOBUFS;  // The last: the whole machine is short of buffers.
        // Give back the memory of what is sent, but not on every call, because
        // the rest has to be copied.
        if (sent_ > out_.size() / 2) out_ = out_.substr(sent_), sent_ = 0;
        return later;
      }
      sent_ += size_t(n);
    }
    out_.clear(), sent_ = 0;
    return true;
  }
  // Hands out whole messages for as long as go_on() says so. What is left stays
  // for next time, and then `more` is true and nothing new is taken in.
  template <class Go, class F>
  bool read(Framing framing, Go&& go_on, F&& on_message) {
    if (!more && !fill()) return false;
    more = true;
    try {
      while (go_on()) {
        size_t size = framing(in_.data() + at_, have_ - at_);
        if (size > in_.size()) in_.resize(size * 2);
        if (!size || have_ - at_ < size) return more = false, true;
        at_ += size;
        on_message(std::string_view(in_.data() + at_ - size, size));
      }
    } catch (const std::invalid_argument&) {
      return false;
    }
    return true;
  }

 private:
  bool fill() {  // Only part of a message is left by now, so there is room.
    memmove(in_.data(), in_.data() + at_, have_ - at_);
    have_ -= at_, at_ = 0;
    ssize_t n = recv(fd_, in_.data() + have_, in_.size() - have_, 0);
    if (n == 0) return false;
    if (n < 0) return errno == EAGAIN || errno == EINTR;
    have_ += size_t(n);
    since = fine_ns();
    return true;
  }
};

// The listening end of a service. Every connection gets a higher number than the
// one before, so a late reply cannot reach whoever connects next.
//
// Whatever one client does must not hurt the others:
//   crowds         only so many connections are open at once, so that there are
//                  always files left for the log. One that says nothing for five
//                  seconds, or leaves an answer unread for as long, is closed.
//                  Honest clients speak every second.
//   floods         a connection gets a short slice of each round. And while it
//                  leaves answers unread, its next question has to wait. Its
//                  part of the kernel's buffers is small too: the kernel has 256 MB
//                  for the whole machine, and our price packets need some of it.
//   slow readers   past 64 MB of answers waiting, for everyone together, whoever
//                  has not caught up within a quarter of a second is cut off. So is
//                  anyone who is 64 MB behind alone. They can come back and ask for
//                  what they missed.
class Door {
 public:
  static constexpr size_t kMost = 512;  // Connections. Twice the number of traders there can be.

 private:
  static constexpr size_t kUnread = 64 << 10, kLimit = 64 << 20;
  static constexpr i64 kSlice = 200'000, kHurry = 250'000'000, kSilent = 5'000'000'000;
  int fd_;
  Framing framing_;
  bool waits_;
  NodeId next_ = 16;
  std::map<NodeId, std::unique_ptr<Pipe>> open_;
  std::vector<pollfd> polls_;
  size_t held_ = 0;  // Memory taken by what waits to be sent, for everyone together.

 public:
  u64 kicked = 0;
  // `waits`: take nothing new while too many answers are waiting. For a service
  // where every question makes a large answer. Never for orders: a slow reader
  // must not hold up another trader.
  Door(int port, Framing framing, bool waits) : fd_(socket(AF_INET, SOCK_STREAM, 0)), framing_(framing), waits_(waits) {
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    auto at = local(port);
    if (bind(fd_, reinterpret_cast<sockaddr*>(&at), sizeof at) || listen(fd_, 64)) fail("listen");
    fcntl(fd_, F_SETFL, O_NONBLOCK);
  }
  ~Door() { close(fd_); }
  void send(NodeId to, std::string_view m) {
    auto i = open_.find(to);
    if (i == open_.end()) return;
    i->second->put(m);
    held_ += m.size();
  }
  // Waits up to `ms` for something new, then gives every connection its turn.
  // Whatever one could not finish in its turn waits for the next call.
  void serve(int ms, const std::function<void(NodeId, std::string_view)>& on_message) {
    polls_.assign(1, {fd_, POLLIN, 0});
    for (auto& [id, p] : open_) {
      short in = p->held() <= kUnread ? POLLIN : 0, out = p->held() ? POLLOUT : 0;
      polls_.push_back({p->fd(), short(in | out), 0});
    }
    if (poll(polls_.data(), nfds_t(polls_.size()), ms) < 0) return;
    size_t k = 1;
    for (auto i = open_.begin(); i != open_.end(); k++) {
      Pipe& p = *i->second;
      bool ok = true;
      if (p.more || polls_[k].revents & ~POLLOUT) {
        i64 end = fine_ns() + kSlice;
        auto go_on = [&] { return p.held() <= kUnread && !(waits_ && held_ > kLimit) && fine_ns() < end; };
        ok = p.read(framing_, go_on, [&](std::string_view m) { on_message(i->first, m); });
      }
      i = ok ? std::next(i) : open_.erase(i);
    }
    if (!polls_[0].revents) return;
    int fd = accept(fd_, nullptr, nullptr);
    if (fd < 0) return;
    if (open_.size() == kMost) return void(close(fd));
    open_.emplace(next_++, std::make_unique<Pipe>(fd));
    int size = 64 << 10;  // Now that it is open, because opening asks for much more.
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
  }
  void flush() {
    i64 now = fine_ns();
    bool full = held_ > kLimit;
    held_ = 0;
    for (auto i = open_.begin(); i != open_.end();) {
      Pipe& p = *i->second;
      bool ok = p.flush() && p.held() <= kLimit && now - p.since <= (full && p.held() ? kHurry : kSilent);
      if (!ok) kicked++;
      held_ += ok ? p.held() : 0;
      i = ok ? std::next(i) : open_.erase(i);
    }
  }
};
}  // namespace flux
