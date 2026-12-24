// Runs one node of a pair (or the witness) on real sockets and files.
//
//   pair --id 0 --dir d0 --listen 127.0.0.1:7100 --peers 127.0.0.1:7100,127.0.0.1:7101,127.0.0.1:7102 --new yes
//
// All decisions are in pair.hpp, and the files are in pair_files.hpp. This one moves
// bytes between machines, keeps time, and tells the operator what is going on.
#include <memory>
#include <random>

#include "pair_files.hpp"
#include "wire.hpp"
using namespace flux;
using pair::Journal;
using pair::Pair;

namespace {
static_assert(pair::kMaxRecord >= sizeof(Rec) + kMaxPayload, "anything a recorder can log must fit");
constexpr size_t kMaxQueue = 64 << 20;  // Bytes waiting for a slow connection. After this, messages to it are dropped.
constexpr size_t kMaxRead = 16 << 20;   // Bytes taken from one connection before the others get a turn.
struct Frame32 {
  u32 len, crc;
};

sockaddr_in address(const std::string& text) {
  size_t colon = text.find(':');
  sockaddr_in a = local(colon == std::string::npos ? 0 : std::stoi(text.substr(colon + 1)));
  if (colon == std::string::npos || inet_pton(AF_INET, text.substr(0, colon).c_str(), &a.sin_addr) != 1) fail("bad address " + text);
  return a;
}

struct Link {
  int fd = -1;
  NodeId id = pair::kNobody;  // Who is at the other end. Clients and peers say so first.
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
  void flush() override {
    i64 from = now();
    journal_.flush();
    // Nothing can be promised meanwhile, so a slow disk looks like a slow pair. Say which it is.
    if (i64 took = now() - from; took > 100'000'000) fprintf(stderr, "pair %u: the disk took %lld ms\n", me_, (long long)(took / 1'000'000));
  }
  // Each node sends on connections it dialed and listens on ones it accepted.
  // Clients only dial, so their answers go back the way they came.
  void send(NodeId to, std::string_view m) override {
    Link* l = nullptr;
    if (to < 3) l = &peer_[to].link;
    for (auto& a : accepted_)
      if (to >= 3 && a->id == to && a->fd >= 0) l = a.get();
    if (!l || l->fd < 0 || l->out.size() - l->sent > kMaxQueue) return;  // Lost. The rules allow that.
    frame(l->out, m);
    l->push();
  }

  void turn(Node& node) {
    dial();
    std::vector<pollfd> fds{{listener_, POLLIN, 0}};
    std::vector<Link*> links{nullptr};
    auto add = [&](Link& l) {
      if (l.fd >= 0) fds.push_back({l.fd, short(l.out.empty() ? POLLIN : POLLIN | POLLOUT), 0}), links.push_back(&l);
    };
    for (auto& p : peer_) add(p.link);
    for (auto& a : accepted_) add(*a);
    i64 wait = std::clamp<i64>((due_ - now() + 999'999) / 1'000'000, 0, 50);
    if (poll(fds.data(), nfds_t(fds.size()), int(wait)) < 0 && errno != EINTR) fail("poll");
    for (size_t i = 1; i < fds.size(); i++) {
      if (fds[i].revents & POLLOUT) links[i]->push();
      if (fds[i].revents & ~POLLOUT) read(*links[i], node);
    }
    if (fds[0].revents) take();
    std::erase_if(accepted_, [](auto& a) { return a->fd < 0; });
    // Timers come after every waiting message, so a burst becomes one batch.
    if (now() >= due_) due_ = INT64_MAX, node.wake(*this);
    journal_.write_out();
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
  };
  static void frame(std::string& out, std::string_view m) {
    Frame32 f{u32(m.size()), crc32(m.data(), m.size())};
    out.append(reinterpret_cast<const char*>(&f), sizeof f).append(m);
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
      p.dialed = t;
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      if (fd < 0) fail("socket");
      tune(fd);
      if (connect(fd, reinterpret_cast<sockaddr*>(&p.where), sizeof p.where) && errno != EINPROGRESS) {
        close(fd);
        continue;
      }
      p.link.fd = fd;
      p.link.id = i;
      p.link.dialed = true;
      frame(p.link.out, {reinterpret_cast<const char*>(&me_), sizeof me_});
      p.link.push();
    }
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
      complain("a message from node " + (l.id == pair::kNobody ? "?" : std::to_string(l.id)) + ": " + why + ". Hung up");
      l.hang_up();
    };
    size_t at = 0;
    while (l.fd >= 0 && l.in.size() - at >= sizeof(Frame32)) {
      Frame32 f;
      memcpy(&f, l.in.data() + at, sizeof f);
      if (f.len > pair::kMaxMessage) return refuse(std::to_string(f.len) + " bytes is too big");
      if (l.in.size() - at - sizeof f < f.len) break;
      std::string_view m(l.in.data() + at + sizeof f, f.len);
      if (crc32(m.data(), m.size()) != f.crc) return refuse("wrong checksum");
      at += sizeof f + f.len;
      if (l.id == pair::kNobody) {
        if (m.size() != sizeof l.id) return refuse("it did not say who it is");
        memcpy(&l.id, m.data(), sizeof l.id);
        // A peer that dials again has restarted. Our old connection to it may
        // lead nowhere, and the first message to find out would be lost.
        if (l.id < 3 && now() - peer_[l.id].dialed > 500'000'000) peer_[l.id].link.hang_up();
      } else if (!l.dialed) {
        if (l.id >= 3 && !sensible(m)) return refuse("it is not made of whole log records");
        node.receive(*this, l.id, m);
      }
    }
    if (gone || l.fd < 0) return l.hang_up();
    l.in.erase(l.in.begin(), l.in.begin() + i64(at));
    // A copy with a blank disk says nothing by itself until all of it is here. An empty
    // message says that it is arriving, or its sender would hang up and start again, for ever.
    if (peer && !l.in.empty()) send(l.id, {});
  }
  // Clients send whole log records, a Rec and its payload. Check before one is stored for good.
  static bool sensible(std::string_view m) {
    pair::Msg head;
    if (m.size() < sizeof head) return false;
    memcpy(&head, m.data(), sizeof head);
    if (head.kind != pair::Say::Submit) return head.kind == pair::Say::Follow;
    bool good = true;
    pair::each_entry(m.substr(sizeof head), [&](const pair::EntryHead&, std::string_view data) {
      Rec r{};
      if (data.size() >= sizeof r) memcpy(&r, data.data(), sizeof r);
      good &= data.size() == sizeof r + r.len && r.len <= kMaxPayload;
    });
    return good;
  }

  const NodeId me_;
  Journal& journal_;
  int listener_;
  Peer peer_[3];
  std::vector<std::unique_ptr<Link>> accepted_;
  i64 due_ = INT64_MAX;
  i64 complained_ = 0;
  u64 unsaid_ = 0;
};

// What an operator should know, in words. Only capitals need somebody to act.
const char* status(const Pair& p, bool witness_itself, bool leader_seen, bool witness_seen) {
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
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv,
            {{"id", ""}, {"dir", ""}, {"listen", ""}, {"peers", ""}, {"new", "no"}, {"rejoin", "no"}, {"beat-ms", "20"}, {"quiet-ms", "200"},
             {"flush", "disk"}, {"file-mb", "64"}, {"max-mb", "4096"}});
  stop_on_signals();
  const NodeId me = NodeId(args.num("id"));
  if (me > pair::kWitness) fail("--id is 0 or 1 for a copy, 2 for the witness");
  pair::Config config;
  config.beat = args.num("beat-ms") * 1'000'000;
  config.quiet = args.num("quiet-ms") * 1'000'000;
  config.max_bytes = size_t(args.num("max-mb")) << 20;
  const bool rejoin = args.str("rejoin") == "yes";
  std::random_device random;
  while (rejoin && !config.blank) config.blank = u64(random()) << 32 | random();
  if (rejoin && me == pair::kWitness) fail("a witness that forgot its votes may not vote again. Stop all three, check that both copies agree, and start a new pair");
  std::filesystem::create_directories(args.str("dir"));
  Journal journal(args.str("dir") + "/journal", args.str("new") == "yes" || rejoin, args.str("flush") == "disk");
  Outside world(me, journal, args.str("listen"), args.str("peers"));
  Pair node(me, config);
  node.start(world, journal.stored);
  journal.stored = {};
  std::unique_ptr<LogWriter> log;
  if (const u64 file_bytes = u64(args.num("file-mb")) << 20; me != pair::kWitness) {
    pair::mend_released_log(args.str("dir"), node, file_bytes);
    log = std::make_unique<LogWriter>(args.str("dir"), 'R', file_bytes);
  }
  fprintf(stderr, "pair %u: started in term %llu with %llu records\n", me, (unsigned long long)node.term(), (unsigned long long)node.last());

  const char* said = "following";
  u64 said_in = 0;
  i64 led = world.now();  // When there last was a leader, as far as this node knows.
  while (!stopping) {
    world.turn(node);
    i64 now = world.now();
    led = node.role() == Pair::Leader ? now : std::max(led, node.heard_leader());
    const char* say = status(node, me == pair::kWitness, now - led < 5 * config.quiet, now - node.heard_witness() < 2 * config.quiet);
    if (node.role() != Pair::Candidate && (say != said || (node.role() == Pair::Leader && node.term() != said_in))) {
      said = say, said_in = node.term();
      fprintf(stderr, "pair %u: term %llu %s\n", me, (unsigned long long)said_in, said);
    }
    if (std::string what = node.take_refusal(); !what.empty()) world.complain(what);
    while (log && log->seq() < node.released()) pair::add_released(*log, node);
    if (log) log->tidy();  // Makes the next files of R on another thread. A pause here would cost the lead.
  }
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "pair: %s\n", e.what());
  return 1;
}
