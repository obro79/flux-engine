// The sockets of one node of a pair: connections to the other two and to clients.
// pair.cpp runs a bare pair on it, and safe.cpp an exchange on two machines.
#pragma once
#include <memory>

#include "pair_files.hpp"
#include "wire.hpp"

namespace flux::pair {
static_assert(kMaxRecord >= sizeof(Rec) + kMaxPayload, "anything a recorder can log must fit");
inline constexpr size_t kMaxQueue = 64 << 20;  // Bytes waiting for a slow connection. After this, messages to it are dropped.
inline constexpr size_t kMaxRead = 16 << 20;   // Bytes taken from one connection before the others get a turn.

inline sockaddr_in address(const std::string& text) {
  size_t colon = text.find(':');
  sockaddr_in a = local(colon == std::string::npos ? 0 : std::stoi(text.substr(colon + 1)));
  if (colon == std::string::npos || inet_pton(AF_INET, text.substr(0, colon).c_str(), &a.sin_addr) != 1) fail("bad address " + text);
  return a;
}

struct Link {
  int fd = -1;
  NodeId id = kNobody;  // Who is at the other end. Clients and peers say so first.
  bool dialed = false;
  std::vector<char> in;
  std::string out;
  size_t sent = 0;  // Of `out`.
  void hang_up() {
    if (fd >= 0) close(fd);
    fd = -1;
    in.clear(), out.clear(), sent = 0;
  }
  void push() {
    while (fd >= 0 && !out.empty()) {
      ssize_t n = ::send(fd, out.data() + sent, out.size() - sent, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == ENOTCONN)) return;
      if (n <= 0) return hang_up();
      sent += size_t(n);
      if (sent > out.size() / 2) out.erase(0, sent), sent = 0;  // Not every time: moving 60 MB for each piece sent is slow.
    }
  }
};

class Outside : public World {
 public:
  Outside(NodeId me, Journal& journal, const std::string& listen_at, const std::string& peers) : me_(me), journal_(journal) {
    auto a = address(listen_at);
    int one = 1;
    listener_ = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (listener_ < 0 || bind(listener_, reinterpret_cast<sockaddr*>(&a), sizeof a) || listen(listener_, 64)) fail("listen at " + listen_at);
    fcntl(listener_, F_SETFL, O_NONBLOCK);
    size_t at = 0;
    for (auto& p : peer_) {
      size_t end = std::min(peers.find(',', at), peers.size());
      p.where = address(peers.substr(at, end - at));
      at = std::min(end + 1, peers.size());
    }
  }

  i64 now() override { return now_ns(); }
  void wake_at(i64 t) override { due_ = t; }
  void append(std::string_view r) override { journal_.add(r); }
  void append_part(std::string_view first) override { journal_.add_part(first); }
  void keep_parts(size_t n) override { journal_.keep_parts(n); }
  void flush() override {
    i64 from = now();
    journal_.flush();
    // Nothing can be promised meanwhile, so a slow disk looks like a slow pair. Say which it is.
    if (i64 took = now() - from; took > 100'000'000) fprintf(stderr, "pair %u: the disk took %lld ms\n", me_, (long long)(took / 1'000'000));
  }
  Outside(const Outside&) = delete;
  ~Outside() {
    close(listener_);
    for (auto& p : peer_) p.link.hang_up();
    for (auto& a : accepted_) a->hang_up();
  }
  // Each node sends on connections it dialed and listens on ones it accepted.
  // Clients only dial, so their answers go back the way they came.
  void send(NodeId to, std::string_view m) override {
    Link* l = nullptr;
    if (to < 3) l = &peer_[to].link;
    for (auto& a : accepted_)
      if (to >= 3 && a->id == to && a->fd >= 0) l = a.get();
    if (!l || l->fd < 0 || l->out.size() - l->sent > kMaxQueue) return;  // Lost. The rules allow that.
    add_frame(l->out, m);
    l->push();
  }

  // Waits for up to `most` ms, if there is nothing to do sooner.
  void turn(Node& node, int most = 50) {
    dial();
    std::vector<pollfd> fds{{listener_, POLLIN, 0}};
    std::vector<Link*> links{nullptr};
    auto add = [&](Link& l) {
      if (l.fd >= 0) fds.push_back({l.fd, short(l.out.empty() ? POLLIN : POLLIN | POLLOUT), 0}), links.push_back(&l);
    };
    for (auto& p : peer_) add(p.link);
    for (auto& a : accepted_) add(*a);
    i64 wait = std::clamp<i64>((due_ - now() + 999'999) / 1'000'000, 0, most);
    if (poll(fds.data(), nfds_t(fds.size()), int(wait)) < 0 && errno != EINTR) fail("poll");
    look_at_the_clock(std::max(seen_, due_));  // Waiting until then was meant.
    for (size_t i = 1; i < fds.size(); i++) {
      if (fds[i].revents & POLLOUT) links[i]->push();
      if (fds[i].revents & ~POLLOUT) read(*links[i], node);
    }
    if (fds[0].revents) take();
    std::erase_if(accepted_, [](auto& a) { return a->fd < 0; });
    // Timers come after every waiting message, so a burst becomes one batch.
    if (now() >= due_) due_ = INT64_MAX, node.wake(*this);
    journal_.write_out();
    look_at_the_clock(seen_);
  }
  // Says that something was refused. The sender tries again and again, so at most
  // one line a second, whoever it is about.
  void complain(const std::string& what) {
    if (now() - complained_ < 1'000'000'000) return void(unsaid_++);
    fprintf(stderr, "pair %u: refused %s%s\n", me_, what.c_str(), unsaid_ ? (". And " + std::to_string(unsaid_) + " more since the last line").c_str() : "");
    complained_ = now(), unsaid_ = 0;
  }

 private:
  struct Peer {
    sockaddr_in where{};
    Link link;
    i64 dialed = 0, heard = 0;
    u64 life = 0;  // The one it named last.
  };
  // The disk above says it for itself, but a write can wait for the disk too, or the machine gave us
  // no time. From outside all of that looks like a slow pair.
  void look_at_the_clock(i64 since) {
    seen_ = now();
    if (i64 late = seen_ - since; late > 100'000'000) fprintf(stderr, "pair %u: stood still for %lld ms\n", me_, (long long)(late / 1'000'000));
  }
  void dial() {
    i64 t = now();
    for (NodeId i = 0; i < 3; i++) {
      Peer& p = peer_[i];
      if (i == me_ || t - p.dialed < (p.link.fd < 0 ? 10'000'000 : 1'000'000'000)) continue;
      if (p.link.fd >= 0) {
        // A cable that was cut and mended can leave a connection waiting for
        // minutes. If the peer has been silent, start a new one.
        if (t - p.heard < 1'000'000'000) continue;
        p.link.hang_up();
      }
      dial(i);
    }
  }
  void dial(NodeId i) {
    Peer& p = peer_[i];
    p.dialed = now();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) fail("socket");
    tune(fd);
    if (connect(fd, reinterpret_cast<sockaddr*>(&p.where), sizeof p.where) && errno != EINPROGRESS) return void(close(fd));
    p.link.fd = fd;
    p.link.id = i;
    p.link.dialed = true;
    add_frame(p.link.out, bytes_of(Hello{kVersion, me_, life_}));
    p.link.push();
  }
  void take() {
    for (int fd; (fd = accept(listener_, nullptr, nullptr)) >= 0;) {
      tune(fd);
      accepted_.push_back(std::make_unique<Link>());
      accepted_.back()->fd = fd;
    }
  }
  void read(Link& l, Node& node) {
    char chunk[1 << 18];
    ssize_t n = 1;
    for (size_t got = 0; got < kMaxRead && (n = recv(l.fd, chunk, sizeof chunk, 0)) > 0; got += size_t(n)) l.in.insert(l.in.end(), chunk, chunk + n);
    bool gone = n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR);
    // Any byte is a sign of life. A big message can take many seconds on a slow line.
    const bool peer = l.id < 3 && !l.dialed;
    if (peer) peer_[l.id].heard = now();
    auto refuse = [&](const std::string& why) {
      complain("a message from node " + (l.id == kNobody ? "?" : std::to_string(l.id)) + ": " + why + ". Hung up");
      l.hang_up();
    };
    size_t at = 0;
    std::string wrong;
    for (std::string_view m; l.fd >= 0 && take_frame({l.in.data() + at, l.in.size() - at}, m, wrong);) {
      at += sizeof(Frame32) + m.size();
      if (l.id == kNobody) {
        Hello hello{};  // An older version may have said less.
        if (m.size() < offsetof(Hello, life) || m.size() > sizeof hello) return refuse("it did not say who it is");
        memcpy(&hello, m.data(), m.size());
        if (hello.version != kVersion) return refuse("it runs version " + std::to_string(hello.version) + ", and this is version " + std::to_string(kVersion));
        if (m.size() != sizeof hello) return refuse("it did not say who it is");
        l.id = hello.id;
        // A peer that has restarted, or that has heard nothing from us for long. Our old connection to
        // it may lead nowhere, and nobody would tell us. If it is the same one and we have dialed just now, then
        // this is its answer to that, and we would go on for ever. The new one is there at once: next in line may
        // be a question about a vote, and an answer that got lost here cost a whole round of the election.
        if (l.id < 3 && l.id != me_ && (peer_[l.id].life != hello.life || now() - peer_[l.id].dialed > 500'000'000)) {
          peer_[l.id].life = hello.life;
          peer_[l.id].link.hang_up();
          dial(l.id);
        }
      } else if (!l.dialed) {
        if (l.id >= 3 && !sensible(m)) return refuse("it is not made of whole log records");
        node.receive(*this, l.id, m);
      }
    }
    if (!wrong.empty()) return refuse(l.id == kNobody ? wrong + " at its first word, so it may run an old version" : wrong);
    if (gone || l.fd < 0) return l.hang_up();
    l.in.erase(l.in.begin(), l.in.begin() + i64(at));
    // A copy with a blank disk says nothing by itself until all of it is here. An empty
    // message says that it is arriving, or its sender would hang up and start again, for ever.
    if (peer && !l.in.empty()) send(l.id, {});
  }
  // Clients send whole log records, a Rec and its payload. Check before one is stored for good.
  static bool sensible(std::string_view m) {
    Msg head;
    if (m.size() < sizeof head) return false;
    memcpy(&head, m.data(), sizeof head);
    if (head.kind != Say::Submit) return head.kind == Say::Follow;
    bool good = true;
    each_entry(m.substr(sizeof head), [&](const EntryHead&, std::string_view data) {
      Rec r{};
      if (data.size() >= sizeof r) memcpy(&r, data.data(), sizeof r);
      good &= data.size() == sizeof r + r.len && r.len <= kMaxPayload;
    });
    return good;
  }

  const NodeId me_;
  const u64 life_ = u64(now_ns());
  Journal& journal_;
  int listener_;
  Peer peer_[3];
  std::vector<std::unique_ptr<Link>> accepted_;
  i64 due_ = INT64_MAX, seen_ = now_ns();
  i64 complained_ = 0;
  u64 unsaid_ = 0;
};

// What an operator should know, in words. Only capitals need somebody to act.
inline const char* status(const Pair& p, bool witness_itself, bool leader_seen, bool witness_seen) {
  if (p.role() == Pair::Leader) {
    if (!p.alone()) return witness_seen ? "leading, both copies agree" : "leading, both copies agree, NO WITNESS: if a copy dies now, the service stops";
    if (witness_seen) return "leading ALONE, one copy only";
    return p.agreed() ? "leading ALONE, one copy only, NO WITNESS" : "leading ALONE but RELEASING NOTHING: no witness, and no full second copy";
  }
  if (leader_seen) return p.blank() ? "following with a BLANK DISK: no vote and no lead until it is refilled" : "following";
  if (witness_itself) return "NO LEADER HEARD: the service is down, or this machine is cut off";
  if (p.blank()) return "NO LEADER HEARD, and this disk is BLANK: only the other copy can lead";
  if (!p.note().allows(p.id())) return "NO LEADER HEARD: only the other copy may lead, it may hold released records that this one lacks";
  return "NO LEADER HEARD: no second node gives its vote";
}
// Prints that when it changes, and each new term that this node leads.
class Status {
  const char* said_ = "following";
  u64 said_in_ = 0;
  i64 led_ = now_ns();  // When there last was a leader, as far as this node knows.

 public:
  void look(const Pair& node, i64 quiet) {
    const i64 now = now_ns();
    const bool leads = node.role() == Pair::Leader;
    led_ = leads ? now : std::max(led_, node.heard_leader());
    const char* say = status(node, node.id() == kWitness, now - led_ < 5 * quiet, now - node.heard_witness() < 2 * quiet);
    if (node.role() == Pair::Candidate || (say == said_ && !(leads && node.term() != said_in_))) return;
    said_ = say, said_in_ = node.term();
    fprintf(stderr, "pair %u: term %llu %s\n", node.id(), (unsigned long long)said_in_, said_);
  }
};
}  // namespace flux::pair
