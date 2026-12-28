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
inline int multicast_sender(int line, int port) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0), size = 4 << 20;
  in_addr on{htonl(INADDR_LOOPBACK)};
  u8 far = 0, loop = 1;
  if (fd < 0 || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &on, sizeof on) || setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &far, sizeof far) ||
      setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop))
    fail("open multicast");
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
  fcntl(fd, F_SETFL, O_NONBLOCK);
  const auto to = group(line, port);
  if (connect(fd, reinterpret_cast<const sockaddr*>(&to), sizeof to)) fail("open multicast");
  return fd;
}
// Every price packet goes out twice. Each line has a socket of its own, with one receiver for good: a socket that
// is told another one for each packet has to find the way there each time, and on macOS that took 20 us and not 3.
// In the made-up open of day/busy_open.py, flat out, it was a third of all that the leader did.
class PriceLines {
  int fd_[2];

 public:
  u64 unsent = 0;
  PriceLines(int port_a, int port_b) : fd_{multicast_sender(0, port_a), multicast_sender(1, port_b)} {}
  PriceLines(const PriceLines&) = delete;
  ~PriceLines() { close(fd_[0]), close(fd_[1]); }
  int socket(int line) const { return fd_[line]; }
  // A full buffer loses the packet, exactly as a network would. Repair covers it.
  void send(int line, std::string_view m) {
    if (::send(fd_[line], m.data(), m.size(), 0) < 0) unsent++;
  }
};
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
// Throws std::invalid_argument if it makes no sense, which ends the connection.
using Framing = size_t (*)(const char*, size_t);

// One non-blocking connection with whole messages in and bytes out.
class Pipe {
  int fd_;
  std::vector<char> in_ = std::vector<char>(1 << 16);
  size_t at_ = 0, have_ = 0, sent_ = 0;  // in_[at_, have_) has arrived and is not used yet.
  std::string out_;

 public:
  bool more = false;     // A whole message is waiting in in_.
  i64 heard = now_ns();  // When it last had something to say.
  i64 owed = 0;          // Since when it has had something to read. Once held() is 0 it has taken that.
  i64 turn = now_ns();   // When it last had a turn. A newcomer stands behind everyone who waits.

  explicit Pipe(int fd) : fd_(fd) { tune(fd); }
  Pipe(const Pipe&) = delete;
  ~Pipe() { close(fd_); }
  int fd() const { return fd_; }
  size_t held() const { return out_.size(); }  // 0 once everything is sent.
  void put(std::string_view m) {
    const bool first = out_.empty();
    out_.append(m);
    if (first) owed = now_ns();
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
    // clear() keeps the room. With hundreds of connections, each after one large answer, that is hundreds of MB.
    out_.clear(), sent_ = 0;
    if (out_.capacity() > 1 << 16) out_.shrink_to_fit();
    return true;
  }
  // Hands out whole messages for as long as go_on() says so. What is left stays
  // for next time, and then `more` is true and nothing new is taken in.
  template <class Go, class F>
  bool read(Framing framing, Go&& go_on, F&& on_message) {
    if (!more && !fill()) return false;
    try {
      while (true) {
        size_t size = framing(in_.data() + at_, have_ - at_);
        if (size > in_.size()) in_.resize(size * 2);
        more = size && have_ - at_ >= size;
        if (!more || !go_on()) return true;
        at_ += size;
        on_message(std::string_view(in_.data() + at_ - size, size));
      }
    } catch (const std::invalid_argument&) {
      return false;
    }
  }

 private:
  bool fill() {  // Only part of a message is left by now, so there is room.
    memmove(in_.data(), in_.data() + at_, have_ - at_);
    have_ -= at_, at_ = 0;
    ssize_t n = recv(fd_, in_.data() + have_, in_.size() - have_, 0);
    if (n == 0) return false;
    if (n < 0) return errno == EAGAIN || errno == EINTR;
    have_ += size_t(n);
    return true;
  }
};

// The listening end of a service. Every connection gets a higher number than the
// one before, so a late reply cannot reach whoever connects next.
//
// Whatever one client does must not hurt the others:
//   talkers        serve() gives everyone who has something to say a turn. The
//                  turns together last one kRound, however many there are.
//   slow readers   while more than kUnread waits for a connection, its next
//                  question is not read. Its part of the kernel's buffers is small
//                  too: the kernel has 256 MB for the whole machine, and our price
//                  packets need some of it. When more than kFull waits for everyone
//                  together, whoever has been owed something for kHurry is cut off.
//                  They can come back and ask for what they missed.
//   crowds         only kMost connections are open at once, so that there are
//                  always files left for the log. One that says nothing for
//                  kPatience, or leaves something unread for as long, is closed.
//                  Taking what it is sent is a sign of life too.
class Door {
 public:
  static constexpr size_t kMost = 512;  // Twice the number of traders there can be.

 private:
  static constexpr size_t kUnread = 64 << 10, kFull = 64 << 20;
  static constexpr int kAtOnce = 64;
  static constexpr i64 kRound = 200'000, kHurry = 50'000'000, kPatience = 5'000'000'000;
  int fd_;
  Framing framing_;
  bool waits_;
  NodeId next_ = 16;  // The next number to give out.
  std::map<NodeId, std::unique_ptr<Pipe>> open_;
  std::vector<pollfd> polls_;
  // When each had its last turn, and who it is. Looking each of 500 up while
  // sorting took longer than a whole round.
  std::vector<std::pair<i64, NodeId>> talkers_;
  size_t held_ = 0;  // Memory taken by what waits to be sent, for everyone together.

 public:
  u64 kicked = 0;
  // `waits`: take no questions while kFull is passed. For a service where every
  // question makes a large answer. Never for orders: a slow reader must not hold
  // up another trader.
  Door(int port, Framing framing, bool waits) : fd_(socket(AF_INET, SOCK_STREAM, 0)), framing_(framing), waits_(waits) {
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    auto at = local(port);
    if (bind(fd_, reinterpret_cast<sockaddr*>(&at), sizeof at) || listen(fd_, int(kMost))) fail("listen");
    fcntl(fd_, F_SETFL, O_NONBLOCK);
  }
  ~Door() { close(fd_); }
  size_t size() const { return open_.size(); }
  void send(NodeId to, std::string_view m) {
    auto i = open_.find(to);
    if (i == open_.end()) return;
    i->second->put(m);
    held_ += m.size();
  }
  // Waits up to `ms` for something new, then gives one round of turns. A turn is
  // an equal part of the round, and at least one message. With 4 talkers a turn is
  // 50 us. With 500 it is one message. Whoever had no turn for the longest time
  // goes first. So nobody waits longer than for one turn of each of the others,
  // however many come and go. on_message ends a connection by throwing
  // std::invalid_argument.
  void serve(int ms, const std::function<void(NodeId, std::string_view)>& on_message) {
    polls_.assign(1, {fd_, POLLIN, 0});
    for (auto& [id, p] : open_) {
      const bool may_ask = p->held() <= kUnread;
      if (may_ask && p->more) ms = 0;  // poll() does not know about messages that are already in our memory.
      polls_.push_back({p->fd(), short((may_ask ? POLLIN : 0) | (p->held() ? POLLOUT : 0)), 0});
    }
    if (poll(polls_.data(), nfds_t(polls_.size()), ms) < 0) return;
    i64 now = now_ns();
    const i64 end = now + kRound;
    talkers_.clear();
    size_t k = 1;
    for (auto& [id, p] : open_) {
      // Anything but POLLOUT: there are bytes to read, or the connection broke.
      const bool speaks = (p->more && p->held() <= kUnread) || polls_[k].revents & ~POLLOUT;
      if (speaks) p->heard = now, talkers_.push_back({p->turn, id});
      k++;
    }
    std::sort(talkers_.begin(), talkers_.end());
    for (auto [since, id] : talkers_) {
      if (now >= end || (waits_ && held_ > kFull)) break;
      Pipe& p = *open_[id];
      p.turn = now;
      const i64 stop = now + kRound / i64(talkers_.size());
      auto go_on = [stop, first = true]() mutable { return std::exchange(first, false) || now_ns() < stop; };
      if (!p.read(framing_, go_on, [&](std::string_view m) { on_message(id, m); })) {
        p.flush();  // The reason, if there was an answer.
        open_.erase(id);
      }
      now = now_ns();
    }
    if (polls_[0].revents) admit();
  }
  // On everybody, and what they sent and we did not read is thrown away.
  void hang_up() {
    for (auto& [id, p] : open_) p->flush();  // Answers that are ready are still true.
    open_.clear(), held_ = 0;
  }
  void flush() {
    const i64 now = now_ns();
    const bool full = held_ > kFull;
    held_ = 0;
    for (auto i = open_.begin(); i != open_.end();) {
      Pipe& p = *i->second;
      bool ok = p.flush();
      if (p.held()) ok &= now - p.owed <= (full ? kHurry : kPatience);
      else ok &= now - std::max(p.heard, p.owed) <= kPatience;
      if (!ok) kicked++;
      held_ += ok ? p.held() : 0;
      i = ok ? std::next(i) : open_.erase(i);
    }
  }

 private:
  // Everybody who waits. A trader hangs up after 50 ms without a welcome and comes
  // back at the end of the line. One at a time, most of those let in would be gone.
  // But no more than kAtOnce, or people who keep coming back would hold up everyone.
  void admit() {
    for (int n = 0, fd, size = 64 << 10; n < kAtOnce && (fd = accept(fd_, nullptr, nullptr)) >= 0; n++) {
      if (open_.size() == kMost) {
        close(fd);
        continue;
      }
      open_.emplace(next_++, std::make_unique<Pipe>(fd));
      setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);  // Now that it is open, because opening asks for much more.
      setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    }
  }
};
}  // namespace flux
