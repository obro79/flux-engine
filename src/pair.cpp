// Runs one node of a pair (or the witness) on real sockets and files.
//
//   pair --id 0 --dir d0 --listen 127.0.0.1:7100 --peers 127.0.0.1:7100,127.0.0.1:7101,127.0.0.1:7102 --new yes
//
// All decisions are in pair.hpp. This file moves bytes, keeps time and writes
// two files: `journal`, the node's own memory, and the numbered log `R`, which
// gets a record only once it is final. Both copies write R, so anything that can
// read a recorder's log can follow the pair on either machine.
#include "pair.hpp"

#include <fstream>
#include <memory>
#include <random>

#include "log.hpp"
#include "wire.hpp"
using namespace flux;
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

// This node's own memory: one file, only ever added to.
class Journal {
 public:
  Journal(const std::string& path, bool blank_ok, bool disk) : disk_(disk) {
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0 || flock(fd_, LOCK_EX | LOCK_NB)) fail("open " + path);
    char chunk[1 << 16];
    for (ssize_t n; (n = read(fd_, chunk, sizeof chunk)) != 0;) {
      if (n < 0) fail("read " + path);
      stored.append(chunk, size_t(n));
    }
    errno = 0;
    if (pair::damaged(stored)) fail(path + " is damaged at byte " + std::to_string(pair::whole(stored)) + ", in a part that was safely stored before");
    if (size_t good = pair::whole(stored); good < stored.size()) {
      fprintf(stderr, "pair: cut a torn end of %zu bytes. The disk had not confirmed them\n", stored.size() - good);
      stored.resize(good);
      if (ftruncate(fd_, off_t(good)) || lseek(fd_, 0, SEEK_END) < 0) fail("cut " + path);
    }
    // Losing this file means forgetting votes and records. Starting blank by
    // accident could hand the lead to a machine that knows nothing.
    if (stored.empty() && !blank_ok) fail(path + " is missing or empty. Use --new yes for a new pair, --rejoin yes for a replaced disk");
    if (!stored.empty() && blank_ok) fail(path + " already holds a log. Leave out --new and --rejoin");
    if (stored.empty()) {  // Make the new file's name survive a power cut too.
      int dir = ::open(std::filesystem::path(path).parent_path().c_str(), O_RDONLY | O_CLOEXEC);
      if (dir < 0 || fsync(dir)) fail("sync directory");
      close(dir);
    }
  }
  std::string stored;
  void add(std::string_view r) { waiting_ += r; }
  // After this the bytes survive the death of this program.
  void write_out() {
    for (size_t at = 0; at < waiting_.size();) {
      ssize_t n = write(fd_, waiting_.data() + at, waiting_.size() - at);
      if (n < 0 && errno != EINTR) fail("write journal");
      at += size_t(std::max<ssize_t>(n, 0));
    }
    waiting_.clear();
  }
  // After this they survive a power cut. If it fails nothing may be promised, so the program ends.
  void flush() {
    write_out();
    if (!disk_) return;
#if defined(__APPLE__)
    if (fcntl(fd_, F_FULLFSYNC)) fail("sync journal");  // Plain fsync stops at the drive's own cache.
#else
    if (fdatasync(fd_)) fail("sync journal");
#endif
  }

 private:
  bool disk_;
  int fd_;
  std::string waiting_;
};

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
  // Says that something was refused. The sender tries again and again, so not every time.
  void complain(const std::string& what) {
    if (what == complaint_ && now() - complained_ < 10'000'000'000) return;
    complaint_ = what, complained_ = now();
    fprintf(stderr, "pair %u: refused %s\n", me_, what.c_str());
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
        if (l.id < 3) peer_[l.id].heard = now();
        if (l.id >= 3 && !sensible(m)) return refuse("it is not made of whole log records");
        node.receive(*this, l.id, m);
      }
    }
    if (gone || l.fd < 0) return l.hang_up();
    l.in.erase(l.in.begin(), l.in.begin() + i64(at));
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
  std::string complaint_;
  i64 complained_ = 0;
};

// R can always be made again from the journal. So look through all of it, and if
// a place is bad, put the end of the log there. The main loop fills in the rest.
// The file is changed in place, because a reader may be waiting at that very spot.
void mend_released_log(const std::string& dir) {
  LogReader reader(dir, 'R');
  std::string why;
  u64 end = 0;
  try {
    Rec r;
    for (const char* payload; reader.next(r, payload);) end = reader.place().offset + record_size(r.len);
  } catch (const std::exception& e) {
    why = e.what();
  }
  // Files after that one. The empty ones are only prepared for later.
  std::vector<std::filesystem::path> later;
  for (auto& e : std::filesystem::directory_iterator(dir)) {
    auto f = e.path().filename().string();
    if (f.starts_with("R-") && f.ends_with(".log") && std::stoull(f.substr(2)) > reader.place().file) later.push_back(e.path());
  }
  for (auto& path : later) {
    u64 word = 0;
    std::ifstream(path, std::ios::binary).read(reinterpret_cast<char*>(&word), sizeof word);
    if (word && why.empty()) why = "a hole after record " + std::to_string(reader.seq());
  }
  if (why.empty()) return;
  fprintf(stderr, "pair: the released log R has %s. Writing the rest again from the journal\n", why.c_str());
  int fd = ::open(log_path(dir, 'R', reader.place().file).c_str(), O_RDWR | O_CLOEXEC);
  if (u64 zero = 0; fd >= 0 && pwrite(fd, &zero, sizeof zero, off_t(end)) != sizeof zero) fail("mend log");
  if (fd >= 0) close(fd);
  for (auto& path : later) std::filesystem::remove(path);
}

// What an operator should know, in words. Only capitals need somebody to act.
const char* status(const Pair& p, bool witness_itself, bool leader_seen, bool witness_seen) {
  if (p.role() == Pair::Leader) {
    if (!p.alone()) return witness_seen ? "leading, both copies agree" : "leading, both copies agree, NO WITNESS: if a copy dies now, the service stops";
    if (witness_seen) return "leading ALONE, one copy only";
    return p.agreed() ? "leading ALONE, one copy only, NO WITNESS" : "leading ALONE but RELEASING NOTHING: no witness, and no full second copy";
  }
  if (leader_seen) return p.blank() ? "following with a BLANK DISK: no vote and no lead until it is refilled" : "following";
  if (witness_itself) return "NO LEADER: the service is down";
  if (p.blank()) return "NO LEADER, and this disk is BLANK: only the other copy can lead";
  if (!p.note().allows(p.id())) return "NO LEADER: only the other copy may lead, it may hold released records that this one lacks";
  return "NO LEADER: no second node gives its vote";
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
  std::unique_ptr<LogWriter> log;
  if (me != pair::kWitness) mend_released_log(args.str("dir")), log = std::make_unique<LogWriter>(args.str("dir"), 'R', u64(args.num("file-mb")) << 20);
  Outside world(me, journal, args.str("listen"), args.str("peers"));
  Pair node(me, config);
  node.start(world, journal.stored);
  journal.stored = {};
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
    while (log && log->seq() < node.released()) {
      const std::string& data = node.entry(log->seq() + 1).data;
      Rec r;
      memcpy(&r, data.data(), sizeof r);
      log->add(r, data.data() + sizeof r);
    }
  }
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "pair: %s\n", e.what());
  return 1;
}
