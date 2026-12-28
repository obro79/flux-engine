// Runs the Pair rules in a small pretend world and breaks everything in it.
//
//   build/pair_node             300 random runs, then a few fixed stories
//   build/pair_node 1 5000 5000 seeds from 5000: one seed repeats one run exactly
#include <functional>
#include <memory>
#include <queue>
#include <random>
#include <set>

#include "pair.hpp"
using namespace flux;
using pair::Pair;

namespace {
constexpr i64 kMs = 1'000'000;
constexpr size_t kMachines = 3, kNodes = 4;  // Two copies, the witness and one client.

struct Wrong : std::runtime_error {
  using runtime_error::runtime_error;
};
struct Killed {};  // Thrown out of flush() to stop a program between writing and syncing.

// Sends numbered records, repeats what it has not seen come back, and checks
// everything the pair tells the outside.
class Client : public Node {
 public:
  u64 made = 0, seen = 0, mine = 0;  // seen: log numbers. mine: my own numbers that came back.
  std::map<u64, std::pair<u64, u64>>* truth = nullptr;
  bool more = true;
  i64 every = kMs;
  void start(World& w, std::string_view) override { w.wake_at(w.now() + kMs); }
  void wake(World& w) override {
    if (more) made++, submit(w, made, made);
    if (w.now() >= again_) {
      again_ = w.now() + 50 * kMs;
      if (mine < made) submit(w, mine + 1, std::min(made, mine + 5000));
      ask(w, true);
    }
    w.wake_at(w.now() + every);
  }
  void receive(World& w, NodeId, std::string_view message) override {
    pair::Msg m;
    memcpy(&m, message.data(), sizeof m);
    if (m.kind != pair::Say::Release) return;
    message.remove_prefix(sizeof m);
    u64 seq = m.seq - 1;
    pair::each_entry(message, [&](const pair::EntryHead& h, std::string_view data) {
      seq++;
      if (data != text(h.n)) throw Wrong("a released record has the wrong contents");
      auto [it, first] = truth->try_emplace(seq, h.term, h.n);
      if (it->second != std::pair(h.term, h.n)) throw Wrong("number " + std::to_string(seq) + " was released twice with different records");
      if (seq != seen + 1) return;
      seen = seq;
      if (h.n != ++mine) throw Wrong("a client's record is missing, doubled or out of order");
    });
    ask(w, false);
  }
  static std::string text(u64 n) { return std::string(n % 40, char('a' + n % 26)) + std::to_string(n); }

 private:
  void ask(World& w, bool again) {
    pair::Msg m{};
    m.kind = pair::Say::Follow;
    m.seq = seen;
    m.yes = again;
    for (NodeId to = 0; to < 2; to++) w.send(to, {reinterpret_cast<char*>(&m), sizeof m});
  }
  void submit(World& w, u64 first, u64 last) {
    pair::Msg m{};
    m.kind = pair::Say::Submit;
    std::string all(reinterpret_cast<char*>(&m), sizeof m);
    for (u64 n = first; n <= last; n++) pair::add_entry(all, {0, n, 0, u32(text(n).size())}, text(n));
    for (NodeId to = 0; to < 2; to++) w.send(to, all);
  }
  i64 again_ = 0;
};

class Town {
 public:
  struct Machine : World {
    Town* town;
    NodeId id;
    std::unique_ptr<Node> node;
    std::string disk;
    size_t safe = 0;  // Bytes that would survive a power cut.
    std::vector<size_t> ends;
    u64 life = 0, timer = 0;
    bool frozen = false, kill_at_sync = false;
    std::vector<std::function<void()>> held;
    bool cut[kNodes] = {};  // One way: from here to there.
    i64 now() override { return town->now_++; }  // A real clock moves between two looks at it, too.
    void send(NodeId to, std::string_view text) override { town->carry(id, to, std::string(text)); }
    void wake_at(i64 t) override {
      u64 number = ++timer, l = life;
      town->at(std::max(t, town->now_), id, [this, number, l] {
        if (number == timer && l == life && node) node->wake(*this);
      });
    }
    void append(std::string_view r) override { disk += r, ends.push_back(disk.size()); }
    void flush() override {
      if (kill_at_sync) throw Killed{};
      safe = disk.size(), ends.clear();
    }
  };

  Machine m[kNodes];
  int fuse[kMachines] = {};  // Lose power after this many more steps.
  double lose = 0, repeat = 0;
  i64 slow = kMs;
  i64 per_byte = 0;  // Not 0: every line is 30 ms long and needs this many ns for each byte.
  u64 carried = 0;   // Bytes, between the two copies.
  std::map<u64, std::pair<u64, u64>> truth;  // number -> what it was the first time anyone released it
  std::map<u64, NodeId> leader;              // term -> who led it
  u64 stale_leads = 0, alone = 0, takeovers = 0, blank_disks = 0;

  explicit Town(u64 seed) : rnd(seed) {
    for (NodeId i = 0; i < kNodes; i++) m[i].town = this, m[i].id = i, boot(i);
  }
  std::mt19937_64 rnd;
  double chance() { return double(rnd() >> 11) * 0x1p-53; }
  i64 between(i64 a, i64 b) { return a + i64(rnd() % u64(b - a + 1)); }
  Pair* copy(NodeId i) { return static_cast<Pair*>(m[i].node.get()); }
  Client* client() { return static_cast<Client*>(m[3].node.get()); }

  void boot(NodeId i, bool blank = false) {
    Machine& x = m[i];
    if (x.node) return;
    x.life++;
    x.frozen = x.kill_at_sync = false;
    x.held.clear();
    if (i < kMachines) {
      pair::Config c;
      if (blank) c.blank = ++blank_disks;
      x.node = std::make_unique<Pair>(i, c);
    } else {
      auto c = std::make_unique<Client>();
      c->truth = &truth;
      x.node = std::move(c);
    }
    std::string stored = x.disk;
    x.node->start(x, stored);
  }
  // A killed program keeps what it wrote. A machine that loses power keeps what
  // was flushed and some of the rest.
  void crash(NodeId i, bool power) {
    Machine& x = m[i];
    x.node.reset();
    x.life++;
    if (!power) return;
    size_t keep = x.safe;
    for (size_t e : x.ends)
      if (rnd() % 2) keep = e;
      else break;
    x.disk.resize(keep);
    x.ends.clear();
  }
  // The documented way: a new empty disk, and --rejoin yes.
  void replace_disk(NodeId i) {
    crash(i, false);
    m[i].disk.clear(), m[i].ends.clear(), m[i].safe = 0;
    boot(i, true);
  }
  // Could any copy win an election if all three were up? If not, the service has stopped for good.
  bool can_go_on() {
    for (NodeId i = 0; i < 2; i++)
      for (NodeId v = 0; v < 3; v++)
        if (v != i && !copy(i)->blank() && !copy(v)->blank() &&
            (copy(v)->note().allows(i) || (copy(i)->note().newer_than(copy(v)->note()) && copy(i)->note().allows(i))))
          return true;
    return false;
  }
  void freeze(NodeId i) { m[i].frozen = true; }
  void thaw(NodeId i) {
    m[i].frozen = false;
    for (auto& f : std::exchange(m[i].held, {})) run(i, f);
  }
  void go(i64 time) {
    i64 end = now_ + time;
    while (!queue_.empty() && queue_.top().t <= end) {
      Event e = queue_.top();
      queue_.pop();
      now_ = std::max(now_, e.t);
      if (e.who == kNodes) {
        e.what();
      } else if (m[e.who].frozen) {
        m[e.who].held.push_back(e.what);
      } else {
        run(e.who, e.what);
      }
    }
    now_ = std::max(now_, end);
  }
  void at(i64 t, NodeId who, std::function<void()> f) { queue_.push({t, count_++, who, std::move(f)}); }
  i64 time() const { return now_; }

 private:
  struct Event {
    i64 t;
    u64 order;
    NodeId who;
    std::function<void()> what;
    bool operator<(const Event& o) const { return t != o.t ? t > o.t : order > o.order; }
  };
  void run(NodeId i, const std::function<void()>& f) {
    try {
      f();
    } catch (const Killed&) {
      return crash(i, false);
    }
    check(i);
    // The nastiest moments are between two steps, so crash there too.
    if (i < kMachines && fuse[i] && !--fuse[i] && m[i].node) crash(i, true);
  }
  void carry(NodeId from, NodeId to, std::string text) {
    if (from != to && (m[from].cut[to] || chance() < lose)) return;
    for (int n = chance() < repeat ? 2 : 1; n; n--) {
      i64 delay = chance() < 0.01 ? between(0, slow * 100) : between(10'000, slow);
      if (i64& free = line_free_[from][to]; per_byte) {
        free = std::max(free, now_) + i64(text.size()) * per_byte;
        delay = free - now_ + 30 * kMs;
        if (from < 2 && to < 2) carried += text.size();
      }
      at(now_ + delay, to, [this, from, to, text, l = m[to].life] {
        if (m[to].node && l == m[to].life) m[to].node->receive(m[to], from, text);
      });
    }
  }
  // After every step: everything any machine calls final must agree with
  // everything ever called final, and no term may have two leaders.
  void check(NodeId i) {
    if (i >= 2 || !m[i].node) return;
    Pair& p = *copy(i);
    if (p.role() == Pair::Leader) {
      auto [it, first] = leader.try_emplace(p.term(), i);
      if (it->second != i) throw Wrong("two leaders in term " + std::to_string(p.term()));
      if (first) takeovers++, checked_[i] = 0;
      alone += p.alone();
      // Promise: whoever is elected holds everything released so far. (A machine
      // frozen during an election can wake and "win" a term that is long over. It
      // may lack records, and it is harmless, because nobody will confirm to it.)
      if (first && leader.rbegin()->second == i && leader.rbegin()->first == p.term())
        for (auto& [seq, r] : truth)
          if (seq > p.last() || p.entry(seq).term != r.first) throw Wrong("a new leader lacks released record " + std::to_string(seq));
    }
    if (p.role() == Pair::Leader && leader.rbegin()->first > p.term()) stale_leads += std::max(p.released(), checked_[i]) - checked_[i];
    if (last_life_[i] != m[i].life) last_life_[i] = m[i].life, checked_[i] = 0;
    for (u64 seq = checked_[i] + 1; seq <= p.released(); seq++) {
      const pair::Entry& e = p.entry(seq);
      auto [it, first] = truth.try_emplace(seq, e.term, e.n);
      if (it->second != std::pair(e.term, e.n)) throw Wrong("two machines released different records as number " + std::to_string(seq));
      checked_[i] = seq;
    }
  }
  i64 now_ = 0;
  u64 count_ = 0;
  std::priority_queue<Event> queue_;
  u64 checked_[2] = {}, last_life_[2] = {};
  i64 line_free_[kNodes][kNodes] = {};  // When each has carried everything it was given.
};

// Heals everything and expects every record to come out exactly once. Or, if a
// disk was replaced, that the pair stopped rather than go on without records.
// Returns whether it went on.
bool settle(Town& t) {
  t.lose = t.repeat = 0;
  for (int& f : t.fuse) f = 0;
  t.slow = kMs;
  for (NodeId i = 0; i < kNodes; i++) {
    for (bool& c : t.m[i].cut) c = false;
    t.m[i].kill_at_sync = false;
    if (t.m[i].frozen) t.thaw(i);
    t.boot(i);
  }
  t.go(500 * kMs);
  t.client()->more = false;
  t.go(20'000 * kMs);
  Client& c = *t.client();
  if (t.blank_disks && !t.can_go_on()) return false;
  if (c.mine != c.made)
    throw Wrong("stuck: " + std::to_string(c.mine) + " of " + std::to_string(c.made) + " came out after everything healed");
  return true;
}

struct Totals {
  u64 records = 0, takeovers = 0, alone = 0, stale = 0, faults = 0, blank_disks = 0, stopped = 0;
};
void random_run(u64 seed, Totals& sum) {
  Town t(seed);
  t.lose = t.chance() < 0.5 ? 0 : t.chance() * 0.2;
  t.repeat = t.chance() * 0.1;
  t.slow = t.between(1, 20) * kMs;
  t.client()->every = t.between(1, 20) * kMs;
  double pace = t.chance();
  int faults = int(t.between(5, 60));
  sum.faults += u64(faults);
  while (faults--) {
    t.go(t.between(0, i64(20 + pace * 1500)) * kMs);
    NodeId a = NodeId(t.rnd() % kMachines), b = (a + 1 + NodeId(t.rnd() % 2)) % kMachines;
    switch (t.rnd() % 12) {
      case 0: t.crash(a, false); break;
      case 1: t.crash(a, true); break;
      case 2: t.m[a].cut[b] = true; break;
      case 3: t.m[a].cut[b] = t.m[b].cut[a] = true; break;
      case 4: t.freeze(a); break;
      case 5: t.thaw(a); break;
      case 6: for (auto& x : t.m) for (bool& c : x.cut) c = false; break;
      case 7: case 8: t.fuse[a] = int(t.between(1, 200)); break;
      case 9: t.m[a].kill_at_sync = true; break;
      case 10: if (a != pair::kWitness && t.blank_disks < 2) t.replace_disk(a); break;
      default: t.boot(a);
    }
    if (t.rnd() % 3 == 0) t.boot(NodeId(t.rnd() % kMachines));
  }
  sum.stopped += !settle(t);
  sum.blank_disks += t.blank_disks;
  sum.records += t.client()->mine;
  sum.takeovers += t.takeovers;
  sum.alone += t.alone > 0;
  sum.stale += t.stale_leads;
}

NodeId wait_leader(Town& t, i64 time = 2000 * kMs) {
  for (i64 end = t.time() + time; t.time() < end; t.go(kMs))
    for (NodeId i = 0; i < 2; i++)
      if (t.m[i].node && !t.m[i].frozen && t.copy(i)->role() == Pair::Leader && t.leader.rbegin()->second == i) return i;
  throw Wrong("nobody took over");
}
void expect(bool ok, const char* what) {
  if (!ok) throw Wrong(what);
}

// Lets time pass until something is so.
void wait_until(Town& t, const char* what, const std::function<bool()>& so) {
  for (i64 end = t.time() + 5000 * kMs; !so(); t.go(kMs / 10))
    if (t.time() > end) throw Wrong(std::string("this never happened: ") + what);
}

// The machine that was away must not lead, even if the up-to-date one dies too.
void old_copy_cannot_lead() {
  Town t(1);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(500 * kMs);
  expect(!t.copy(a)->alone(), "the pair never formed");
  t.crash(b, true);
  t.go(1000 * kMs);
  expect(t.copy(a)->alone(), "the leader did not carry on alone");
  u64 done = t.copy(a)->released();
  t.crash(a, true);
  t.boot(b);
  t.go(5000 * kMs);
  expect(t.copy(b)->role() != Pair::Leader && t.copy(b)->last() < done, "a copy without the newest records took over");
  settle(t);
}
// Nobody may act without a second voice.
void one_machine_stops() {
  Town t(2);
  NodeId a = wait_leader(t);
  t.go(500 * kMs);
  t.crash(a ^ 1, false);
  t.crash(pair::kWitness, false);
  t.go(50 * kMs);
  u64 done = t.copy(a)->released();
  t.go(5000 * kMs);
  expect(t.copy(a)->released() == done, "a machine that heard from nobody kept releasing");
  expect(t.copy(a)->role() != Pair::Leader, "a machine that heard from nobody still claims to lead");
  settle(t);
}
// With both copies up the witness is not needed.
void witness_may_die() {
  Town t(3);
  NodeId a = wait_leader(t);
  t.go(500 * kMs);
  t.crash(pair::kWitness, true);
  u64 done = t.copy(a)->released();
  t.go(2000 * kMs);
  expect(t.copy(a)->released() > done + 1000 && t.leader.size() == 1, "losing the witness disturbed a healthy pair");
  settle(t);
}
void blank_disk_waits() {
  Town t(4);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(500 * kMs);
  t.crash(a, true);
  t.replace_disk(b);
  t.go(3000 * kMs);
  expect(t.copy(b)->role() != Pair::Leader, "a blank copy led");
  t.crash(b, false);  // It must not forget that it is blank.
  t.boot(b);
  t.go(3000 * kMs);
  expect(t.copy(b)->role() != Pair::Leader, "a blank copy led after a restart");
  t.boot(a);
  t.go(3000 * kMs);
  t.crash(a, false);
  expect(wait_leader(t) == b, "a refilled copy could not take over");
  settle(t);
}
// The disk is replaced while the leader still counts that copy as present, so its
// next message says "either copy may lead". Then the leader dies, its disk intact,
// at every millisecond of the refilling. Any record lost would throw.
void quick_blank_disk() {
  bool early = false, late = false;
  for (i64 wait = 0; wait < 30; wait++) {
    Town t(1);
    NodeId a = wait_leader(t), b = a ^ 1;
    t.go(500 * kMs);
    t.replace_disk(b);
    t.go(wait * kMs);
    t.crash(a, false);
    t.go(2000 * kMs);
    (t.copy(b)->role() == Pair::Leader ? late : early) = true;
    expect(settle(t), "it stopped for good, though no disk with records was lost");
  }
  expect(early && late, "the story needs both: a copy still blank, and one refilled in time");
}
// The same, but the leader notices and starts again without it. The blank copy
// cannot answer, so it is never filled.
void unfilled_blank_disk() {
  Town t(1);
  NodeId a = wait_leader(t), b = a ^ 1, w = pair::kWitness;
  t.go(3000 * kMs);
  t.m[a].cut[w] = t.m[w].cut[a] = true;  // Two healthy copies do not need the witness.
  t.go(300 * kMs);
  t.replace_disk(b);
  t.go(150 * kMs);
  t.m[b].cut[a] = true;
  t.go(1000 * kMs);
  t.crash(a, false);
  t.go(3000 * kMs);
  expect(t.copy(b)->role() != Pair::Leader, "a blank copy led");
  settle(t);
}
// The witness is gone for good. Both copies are up and undamaged, but each once
// wrote down "only me". The newer of the two notes must win.
void two_good_copies_go_on() {
  Town t(1);
  NodeId a = wait_leader(t), b = a ^ 1, w = pair::kWitness;
  t.slow = kMs / 10;  // Nothing arrives late, for the two times below.
  t.go(500 * kMs);
  t.m[a].cut[b] = t.m[b].cut[a] = true;
  t.go(160 * kMs);  // a gives up b after 200 ms, when it still hears the witness. But its note does not arrive.
  t.m[a].cut[w] = t.m[w].cut[a] = true;
  t.go(2000 * kMs);
  expect(t.copy(b)->role() == Pair::Leader && t.copy(a)->note().only == a, "the story needs the other copy to lead, and two notes that say only me");
  t.crash(w, false);
  t.crash(b, false);
  for (NodeId x : {b, w}) t.m[a].cut[x] = t.m[x].cut[a] = false;
  t.boot(b);
  t.go(3000 * kMs);
  expect(t.copy(b)->role() == Pair::Leader && !t.copy(b)->alone(), "two healthy copies did not go on without the witness");
  settle(t);
}
// A disk that said "stored" and lied. Nobody can prevent that. The pair must
// notice, carry on, and fill the copy again.
void lying_disk_is_refilled() {
  Town t(7);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(300 * kMs);
  std::string old = t.m[b].disk;
  t.go(300 * kMs);
  t.crash(b, false);
  t.m[b].disk = old, t.m[b].safe = old.size(), t.m[b].ends.clear();
  t.boot(b);
  t.go(3000 * kMs);
  expect(t.copy(b)->last() + 100 > t.copy(a)->last() && !t.copy(a)->alone(), "the copy was not refilled");
  settle(t);
}
// The same, but the disk lies while the copy is still being filled, so the leader is
// already alone and its note does not change. It must start over with that copy.
void lying_disk_is_filled_from_the_start() {
  Town t(7);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(300 * kMs);
  t.crash(b, false);
  t.go(400'000 * kMs);  // About 20 MB behind, so 20 messages.
  std::string old = t.m[b].disk;
  u64 before = t.copy(a)->last();
  t.boot(b);
  u64 start = t.copy(b)->last();
  wait_until(t, "the first part arrives", [&] { return t.copy(b)->last() > start; });
  t.go(3 * kMs);  // The leader has heard that this much is stored.
  expect(t.copy(b)->last() < before && t.copy(a)->alone(), "the story needs a copy that is still being filled");
  t.crash(b, false);
  t.m[b].disk = old, t.m[b].safe = old.size(), t.m[b].ends.clear();
  t.boot(b);
  t.go(10'000 * kMs);
  expect(t.copy(b)->last() + 100 > t.copy(a)->last() && !t.copy(a)->alone(), "the copy was not refilled");
}
// A copy that was refilled must know so after a restart, or it could never take over.
// Twenty times, because a late message can make the leader write one more note, and that would
// store it too.
void refilled_copy_remembers() {
  for (u64 seed = 1; seed <= 20; seed++) {
    Town t(seed);
    NodeId a = wait_leader(t), b = a ^ 1;
    t.go(500 * kMs);
    t.replace_disk(b);
    t.go(3000 * kMs);
    expect(!t.copy(a)->alone(), "the story needs a refilled copy");
    t.crash(a, true);
    t.crash(b, true);
    t.boot(b);
    t.go(3000 * kMs);
    expect(t.copy(b)->role() == Pair::Leader, "a copy that had everything did not take over after a restart");
  }
}
// Copy 0 no longer hears the leader, but the witness does. Nobody may be thrown out.
// Copy 0 is the one that loses patience first, before the note "only 1" can stop it.
void deaf_copy_does_no_harm() {
  for (u64 seed = 1; seed <= 20; seed++) {
    Town t(seed);
    t.go(1000 * kMs);  // The pair forms.
    if (wait_leader(t) == 0) t.crash(0, false);
    t.go(1000 * kMs);
    t.boot(0);
    t.go(1000 * kMs + i64(seed) * kMs);
    expect(t.copy(1)->role() == Pair::Leader && !t.copy(1)->alone(), "the story needs copy 1 to lead a whole pair");
    const size_t leaders = t.leader.size();
    t.m[1].cut[0] = true;
    t.go(3000 * kMs);
    expect(t.leader.size() == leaders, "a copy that hears nothing threw out a healthy leader");
  }
}
// Records never stop coming. A copy that comes back must still become level.
void catches_up_under_load() {
  Town t(4);
  t.client()->every = kMs / 20;
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(500 * kMs);
  t.crash(b, false);
  t.go(500 * kMs);
  t.boot(b);
  t.go(5000 * kMs);
  expect(!t.copy(a)->alone(), "under steady load the leader stayed alone");
}
// A big record needs a second on the line. Answers to older questions still arrive
// meanwhile, then nothing does. The leader must not send it a second time.
void slow_line_carries_a_record_once() {
  Town t(5);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(500 * kMs);
  t.crash(3, false);
  t.per_byte = 100;
  t.go(500 * kMs);
  t.carried = 0;
  expect(!t.copy(a)->alone() && t.copy(a)->put_forward(t.m[a], 77, 1, std::string(10'000'000, 'x')), "the story needs a healthy pair");
  t.go(500 * kMs);
  expect(t.copy(a)->alone(), "the story needs a partner that is silent for longer than the quiet time");
  t.go(3000 * kMs);
  expect(t.copy(b)->last() == t.copy(a)->last() && !t.copy(a)->alone(), "the record never reached the other copy");
  expect(t.carried < 11'000'000, "the line carried it more than once");
}
// A copy leads, sends a long batch that is lost, and loses the lead and those records.
// When it leads again it must not go on waiting for the answer to that batch.
void leads_again_afresh() {
  Town t(4);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(500 * kMs);
  t.crash(3, false);
  t.go(200 * kMs);  // Nothing else is on its way now.
  for (NodeId x : {b, pair::kWitness}) t.m[a].cut[x] = t.m[x].cut[a] = true;
  for (u64 n = 1; n <= 5000; n++) t.copy(a)->put_forward(t.m[a], 77, n, "lost");
  const u64 longest = t.copy(a)->last();
  t.go(500 * kMs);
  t.boot(3);
  for (NodeId x : {b, pair::kWitness}) t.m[a].cut[x] = t.m[x].cut[a] = false;
  t.go(1000 * kMs);
  expect(t.copy(b)->role() == Pair::Leader && t.copy(a)->last() < longest, "the story needs a copy that lost its records");
  t.crash(b, false);
  t.go(1000 * kMs);
  expect(t.copy(a)->role() == Pair::Leader && t.copy(a)->last() < longest, "the story needs a copy that leads again");
  const u64 done = t.copy(a)->released();
  t.go(500 * kMs);
  expect(t.copy(a)->released() > done + 300, "a copy that leads again releases nothing");
  settle(t);
}
// What a program that shares a Node with the pair relies on, such as an exchange: it
// puts a command forward, learns when it is final, and learns that the lead was lost.
void shares_a_node() {
  Town t(9);
  t.crash(3, false);  // Only the program's own commands here.
  constexpr NodeId kTrader = 77;
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(500 * kMs);
  const u64 term = t.copy(a)->term(), first = t.copy(a)->last() + 1;
  expect(!t.copy(b)->put_forward(t.m[b], kTrader, 1, "x"), "a follower took a command");
  expect(!t.copy(a)->put_forward(t.m[a], kTrader, 2, "x"), "a command was taken out of order");
  expect(t.copy(a)->put_forward(t.m[a], kTrader, 1, "buy") && !t.copy(a)->put_forward(t.m[a], kTrader, 1, "buy"), "a command was not taken exactly once");
  expect(t.copy(a)->newest_from(kTrader) == 1 && t.copy(a)->released() < first, "a command was final before anybody stored it");
  t.go(100 * kMs);
  for (NodeId i : {a, b}) expect(t.copy(i)->released() == first && t.copy(i)->entry(first).data == "buy", "a command was not released on both machines");

  for (NodeId x : {b, pair::kWitness}) t.m[a].cut[x] = t.m[x].cut[a] = true;
  expect(t.copy(a)->put_forward(t.m[a], kTrader, 2, "lost"), "the story needs a leader that does not know yet");
  t.go(2000 * kMs);
  expect(t.copy(a)->released() == first && t.copy(a)->role() != Pair::Leader, "a leader that was cut off did not say that it lost the lead");
  expect(t.copy(b)->role() == Pair::Leader && t.copy(b)->term() > term && t.copy(b)->newest_from(kTrader) == 1, "the new leader knows a command nobody told it");
  expect(t.copy(b)->put_forward(t.m[b], kTrader, 2, "sent again"), "the new leader did not take the command");
  for (NodeId x : {b, pair::kWitness}) t.m[a].cut[x] = t.m[x].cut[a] = false;
  t.go(2000 * kMs);
  for (NodeId i : {a, b}) expect(t.copy(i)->newest_from(kTrader) == 2 && t.copy(i)->entry(t.copy(i)->released()).data == "sent again", "a command that was dropped did not make room");
}
// The witness is killed after writing the note "only a", before the sync. It reads
// the note back from the system's memory and confirms it. Then the power goes.
void restart_syncs_first() {
  Town t(1);
  NodeId a = wait_leader(t), b = a ^ 1, w = pair::kWitness;
  t.go(500 * kMs);
  t.crash(b, false);
  t.m[w].kill_at_sync = true;
  wait_until(t, "the witness stores the note", [&] { return !t.m[w].node; });
  t.boot(w);
  t.go(1000 * kMs);
  expect(t.copy(a)->alone() && t.copy(a)->agreed(), "the story needs a leader alone");
  t.crash(w, true);
  t.crash(a, true);
  t.boot(w);
  t.boot(b);
  t.go(3000 * kMs);
  expect(t.copy(b)->role() != Pair::Leader, "an old copy led");
  settle(t);
}
// A vote must survive any crash, or one node could elect two leaders in a term.
void vote_survives() {
  struct Desk : World {
    std::string disk, unsynced, reply;
    bool kill_at_sync = false;
    i64 now() override { return 1; }
    void send(NodeId, std::string_view m) override { reply = m; }
    void wake_at(i64) override {}
    void append(std::string_view r) override { unsynced += r; }
    void flush() override {
      if (kill_at_sync) throw Killed{};
      disk += unsynced, unsynced.clear();
    }
  } desk;
  auto start = [&] {
    auto p = std::make_unique<Pair>(pair::kWitness, pair::Config{});
    p->start(desk, desk.disk + desk.unsynced);
    return p;
  };
  auto ask = [&](Pair& p, NodeId from, u64 term) {
    pair::Msg m{};
    m.kind = pair::Say::Ask;
    m.term = m.seq = term;
    p.receive(desk, from, pair::bytes_of(m));
    memcpy(&m, desk.reply.data(), sizeof m);
    return m.yes == 1;
  };
  auto p = start();
  expect(ask(*p, 0, 1), "a free vote was refused");
  expect(ask(*p, 0, 1) && !ask(*p, 1, 1), "it voted for two");
  desk.unsynced.clear();  // The power goes.
  p = start();
  expect(!ask(*p, 1, 1), "it forgot its vote");
  desk.kill_at_sync = true;
  try {
    ask(*p, 0, 2);
  } catch (const Killed&) {
  }
  desk.kill_at_sync = false;
  p = start();  // It finds a vote that never reached the disk.
  expect(ask(*p, 0, 2), "it refused the same copy the second time");
  desk.unsynced.clear();
  p = start();
  expect(!ask(*p, 1, 2), "it gave away a vote it had not synced, and forgot it");
}
// Both copies wrote different records under the same numbers. Only one of them
// was released, and the other must give way.
void two_pasts() {
  Town t(8);
  NodeId a = wait_leader(t), b = a ^ 1, w = pair::kWitness;
  t.go(500 * kMs);
  t.m[a].cut[b] = t.m[b].cut[a] = t.m[a].cut[w] = t.m[w].cut[a] = true;
  wait_until(t, "a takeover", [&] { return t.leader.size() == 2; });
  wait_until(t, "a record of term 2", [&] { return t.copy(b)->entry(t.copy(b)->last()).term == 2; });
  t.crash(b, false);
  t.go(300 * kMs);
  t.boot(b);
  u64 at = t.copy(b)->last();  // Where the next leader starts comparing.
  wait_until(t, "a third leader", [&] { return t.leader.size() == 3; });
  expect(t.copy(a)->last() > at && t.copy(a)->entry(at).term != t.copy(b)->entry(at).term, "the story needs two different pasts");
  t.m[a].cut[b] = t.m[b].cut[a] = t.m[a].cut[w] = t.m[w].cut[a] = false;
  t.go(1000 * kMs);
  expect(!t.copy(b)->alone(), "the pair did not form again");
  t.crash(b, true);
  expect(wait_leader(t) == a, "the mended copy could not take over");
  settle(t);
}
// What may be cut off a journal without a word, and what may not.
void torn_end() {
  Town t(5);
  t.go(1000 * kMs);
  std::string disk = t.m[0].disk;
  expect(pair::whole(disk) == disk.size() && !pair::damaged(disk), "whole storage was called torn");
  for (size_t n = disk.size() - 200; n < disk.size(); n++) expect(pair::whole({disk.data(), n}) <= n && !pair::damaged({disk.data(), n}), "a torn end was called damage");
  std::string bad = disk;
  bad[disk.size() / 2] ^= 1;
  expect(pair::whole(bad) <= disk.size() / 2 && pair::damaged(bad), "damage was not noticed");
  // The disk kept a later part of the last write, but not an earlier one.
  std::string hole = disk + pair::stored_form(pair::kState, pair::bytes_of(pair::State{})) + pair::stored_form(pair::kState, pair::bytes_of(pair::State{}));
  hole[disk.size() + 20] ^= 1;
  expect(pair::whole(hole) == disk.size() && !pair::damaged(hole), "bytes that were never synced were called damage");
  // The limit: if the last synced bytes go bad together with the mark behind them,
  // that looks just the same, so they are cut although they had been confirmed.
  std::string end = disk;
  std::fill(end.end() - 40, end.end(), '\0');
  expect(pair::whole(end) < disk.size() && !pair::damaged(end), "pair_msg.hpp says that this cannot be told from a crash");
}
// The client is told nothing, so the program must be able to say it.
void refusals_are_reported() {
  struct Nowhere : World {
    i64 now() override { return time; }
    void send(NodeId, std::string_view) override {}
    void wake_at(i64) override {}
    void append(std::string_view) override {}
    void flush() override {}
    i64 time = 0;
  } w;
  pair::Config c;
  c.max_bytes = 100 << 20;
  Pair p(0, c);
  p.start(w, "");
  w.time = c.quiet;
  p.wake(w);
  auto hear = [&](pair::Say kind) {
    pair::Msg m{};
    m.kind = kind, m.yes = 1, m.term = p.term(), m.seq = 1;
    p.receive(w, pair::kWitness, pair::bytes_of(m));
  };
  hear(pair::Say::Would), hear(pair::Say::Vote);
  expect(p.role() == Pair::Leader, "the story needs a leader");
  auto submit = [&](u64 n, size_t size) {
    pair::Msg head{};
    head.kind = pair::Say::Submit;
    std::string m(pair::bytes_of(head));
    pair::add_entry(m, {0, n, 0, u32(size)}, std::string(size, 'x'));
    p.receive(w, 3, m);
    return p.take_refusal();
  };
  expect(submit(1, pair::kMaxRecord).empty() && p.last() == 1, "the largest record was refused");
  expect(submit(2, pair::kMaxRecord + 1).find("too big") != std::string::npos, "a record was refused without a word");
  expect(submit(2, pair::kMaxRecord).find("memory") != std::string::npos && p.last() == 1, "a full memory was not reported");
}
// Copy b was away for a moment and comes back over a 100 Mbit/s line. It lacks 300
// records of 1 MB. That is less than 4096 records, but 24 seconds of line time. The
// leader and the witness are well all along, and could go on releasing alone.
void coming_back_stops_nobody() {
  Town t(5);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(500 * kMs);
  t.crash(3, false);
  t.crash(b, false);
  t.go(1000 * kMs);
  t.per_byte = 80;
  Pair& p = *t.copy(a);
  for (u64 n = 1; n <= 300; n++) p.put_forward(t.m[a], 77, n, std::string(1'000'000, 'x'));
  t.go(200 * kMs);
  expect(p.alone() && p.released() == p.last(), "the story needs a leader that releases alone");
  auto delay = [&](u64 n) {
    const i64 from = t.time();
    expect(p.put_forward(t.m[a], 78, n, "small"), "the story needs the same leader");
    while (p.released() < p.last() && t.time() < from + 60'000 * kMs) t.go(kMs);
    return (t.time() - from) / kMs;
  };
  const i64 before = delay(1);
  t.boot(b);
  t.go(200 * kMs);
  const i64 after = delay(2);
  printf("     a small record was released after %lld ms while b was away, and after %lld ms once b came back\n", (long long)before, (long long)after);
  expect(after < 1000, "a copy that comes back stops the service until it has everything");
}
// One copy dies, and the witness stores "only me" for the other. Then the witness dies
// too. The last one goes on: nobody else can win. Once it restarts it stops.
void last_one_goes_on() {
  Town t(2);
  NodeId a = wait_leader(t);
  t.go(500 * kMs);
  t.crash(a ^ 1, false);
  t.go(1000 * kMs);
  t.crash(pair::kWitness, false);
  t.go(1000 * kMs);
  u64 done = t.copy(a)->released();
  t.go(5000 * kMs);
  expect(t.copy(a)->released() > done + 100, "the last one stopped, though the witness had agreed");
  t.crash(a, false);
  t.boot(a);
  t.go(5000 * kMs);
  expect(t.copy(a)->role() != Pair::Leader, "one machine alone was elected");
}
// One reader asks for everything from record 1. How much work is that for the leader before
// it may do anything else, such as saying that it is alive?
void one_question_is_little_work() {
  struct Counts : World {
    size_t bytes = 0;
    i64 time = 0;
    i64 now() override { return time; }
    void send(NodeId to, std::string_view m) override { bytes += to == 9 ? m.size() : 0; }
    void wake_at(i64) override {}
    void append(std::string_view) override {}
    void flush() override {}
  } w;
  Pair p(0, {});
  p.start(w, "");
  w.time = pair::Config{}.quiet;
  p.wake(w);
  auto hear = [&](NodeId from, pair::Say kind) {
    pair::Msg m{};
    m.kind = kind, m.yes = 1, m.term = p.term(), m.note = p.note(), m.seq = kind == pair::Say::Follow ? 0 : 1;
    p.receive(w, from, pair::bytes_of(m));
  };
  hear(pair::kWitness, pair::Say::Would), hear(pair::kWitness, pair::Say::Vote);
  for (u64 n = 1; n <= 600; n++) p.put_forward(w, 77, n, std::string(1'000'000, 'x'));
  p.wake(w);
  hear(pair::kWitness, pair::Say::Confirm);
  expect(p.released() == 600, "the story needs a leader that released everything");
  const i64 from = now_ns();
  hear(9, pair::Say::Follow);
  printf("     one question from a reader: %zu MB copied before the leader does anything else, %lld ms\n", w.bytes / 1'000'000, (long long)(now_ns() - from) / kMs);
  expect(w.bytes < 70'000'000, "one question from a reader makes the leader copy the whole log at once");
}
// A leader that is frozen, replaced and thawed must give way without harm.
void frozen_leader_gives_way() {
  Town t(6);
  NodeId a = wait_leader(t);
  t.go(500 * kMs);
  t.freeze(a);
  t.go(2000 * kMs);
  expect(t.copy(a ^ 1)->role() == Pair::Leader, "nobody replaced a frozen leader");
  expect(t.copy(a)->role() == Pair::Leader, "the story needs two that think they lead");
  t.thaw(a);
  t.go(1000 * kMs);
  expect(t.copy(a)->role() == Pair::Follower && !t.copy(a ^ 1)->alone(), "the old leader did not rejoin");
  settle(t);
}
// Nobody hears anybody for less than twice the quiet time, or the leader itself sleeps for as
// long. Then it dies. The other copy had everything released, so it must go on, whenever
// that is. If the leader had written "only me" because it heard nothing, it could not.
void silence_everywhere_is_no_death() {
  for (bool sleeps : {false, true})
    for (i64 silent = 150; silent < 350; silent += 7)
      for (i64 later : {0, 1, 2, 3, 5, 10, 30, 60}) {
        Town t{u64(silent)};
        NodeId a = wait_leader(t);
        t.go(500 * kMs);
        expect(!t.copy(a)->alone(), "the pair never formed");
        if (sleeps)
          for (NodeId i = 0; i < kMachines; i++) t.freeze(i);
        for (NodeId i = 0; i < kMachines; i++)
          for (NodeId j = 0; j < kMachines; j++) t.m[i].cut[j] = !sleeps;
        t.go(silent * kMs);
        for (NodeId i = 0; i < kMachines; i++) {
          if (sleeps) t.thaw(i);
          for (NodeId j = 0; j < kMachines; j++) t.m[i].cut[j] = false;
        }
        t.go(later * kMs);
        if (t.copy(a)->role() != Pair::Leader || t.leader.rbegin()->second != a) continue;  // The other one leads already.
        t.crash(a, false);
        t.go(1000 * kMs);
        expect(t.copy(a ^ 1)->role() == Pair::Leader, "everybody was silent for a moment, and then the death of the leader stopped the service");
      }
}
// Both copies stand still at once, as when the disk they share holds them up. Everybody is well again right after, so the
// leader goes on. It once took its own sleep for the silence of the others, gave up, and there was an election for nothing.
// The other copy may ask for votes at once when it wakes, so the leader wakes a moment before it.
void own_sleep_is_no_silence() {
  for (i64 asleep = 110; asleep < 3000; asleep += 90) {
    Town t{u64(asleep)};
    NodeId a = wait_leader(t);
    t.go(500 * kMs);
    const u64 term = t.copy(a)->term();
    expect(!t.copy(a)->alone(), "the pair never formed");
    t.freeze(0), t.freeze(1);
    t.go(asleep * kMs);
    t.thaw(a);
    t.go(5 * kMs);
    expect(t.copy(a)->role() == Pair::Leader, "a leader took its own sleep for the silence of the others");
    t.thaw(a ^ 1);
    t.go(300 * kMs);
    expect(t.copy(a)->role() == Pair::Leader && t.copy(a)->term() == term, "an election for nothing after both copies had slept");
    expect(!t.copy(a)->alone(), "the leader did not listen to a copy that had slept as well");
  }
}
// But a leader that is cut off gives up, also if it never gets enough time: only the first sleep counts.
void sleeps_are_excused_once() {
  for (i64 asleep : {90, 110, 150, 190, 250}) {
    Town t{u64(asleep)};
    NodeId a = wait_leader(t);
    t.go(500 * kMs);
    for (NodeId i = 0; i < kMachines; i++) t.m[a].cut[i] = t.m[i].cut[a] = true;
    const i64 from = t.time();
    while (t.copy(a)->role() == Pair::Leader && t.time() < from + 3000 * kMs) {
      t.freeze(a);
      t.go(asleep * kMs);
      t.thaw(a);
      t.go(kMs);
    }
    expect(t.time() - from < 1000 * kMs, "a leader that hears nobody goes on, because it sleeps again and again");
    settle(t);
  }
}
// The disk needs longer than anybody's patience for a copy's own vote. The others are asked after that, so the
// time to answer begins then. Counted from before, the answer comes too late, and each election needs a second one.
void slow_disk_leaves_time_to_vote() {
  struct Slow : World {
    i64 time = 0, due = 0;
    i64 now() override { return time; }
    void send(NodeId, std::string_view) override {}
    void wake_at(i64 t) override { due = t; }
    void append(std::string_view) override {}
    void flush() override { time += 490 * kMs; }
  } w;
  Pair p(0, {});
  p.start(w, "");
  w.time = w.due;
  p.wake(w);
  pair::Msg m{};
  m.kind = pair::Say::Would, m.yes = 1, m.seq = p.term() + 1;
  p.receive(w, pair::kWitness, pair::bytes_of(m));
  expect(p.role() == Pair::Candidate, "the story needs a candidate");
  expect(w.due - w.time >= pair::Config{}.quiet, "a copy asks for a vote and has no patience left for the answer");
}
// The other copy is dead, and of what the witness says one answer arrives every 110 ms or so.
// The silences between them must not excuse the dead one again and again.
void a_bad_line_to_the_witness_is_enough() {
  Town t(8);
  NodeId a = wait_leader(t);
  t.go(500 * kMs);
  t.crash(a ^ 1, false);
  u64 done = t.copy(a)->released();
  for (int n = 0; n < 20; n++) {
    t.m[pair::kWitness].cut[a] = true;
    t.go(110 * kMs);
    t.m[pair::kWitness].cut[a] = false;
    const i64 heard = t.copy(a)->heard_witness();
    wait_until(t, "the witness is heard", [&] { return t.copy(a)->heard_witness() > heard; });
  }
  expect(t.copy(a)->alone() && t.copy(a)->released() > done + 1000, "the leader waited for a dead copy, though it heard the witness");
  settle(t);
}
}  // namespace

// Whoever gets a snapshot has to know each client's last record in it, not in the whole log.
void clients_at_any_place() {
  pair::MemoryLog log;
  std::vector<std::map<NodeId, u64>> then{{}};
  auto as_map = [](const std::vector<pair::Newest>& all) {
    std::map<NodeId, u64> m;
    for (auto& c : all) m[c.client] = c.n;
    return m;
  };
  for (u64 i = 1; i <= 60; i++) {
    const NodeId client = pair::kFirstClient + NodeId(i * i % 7 % 3);
    auto now = then.back();
    log.add({1 + i / 20, ++now[client], client, 1}, "x");
    then.push_back(now);
  }
  auto look = [&](const pair::MemoryLog& l) {
    for (u64 seq = l.begin(); seq <= l.last(); seq++) expect(as_map(l.newest_at(seq)) == then[seq], "a client's last record is wrong");
  };
  look(log);
  log.forget(25);
  look(log);
  log.cut(50);
  look(log);
  pair::MemoryLog other;
  other.begin_at(30, log.term_at(30), log.sum_at(30), log.newest_at(30), log.reigns_to(30));
  for (u64 i = 31; i <= log.last(); i++) other.add({log.at(i).term, log.at(i).n, log.at(i).client, 1}, log.at(i).data);
  look(other);
  expect(other.sum_at(other.last()) == log.sum_at(log.last()), "a log that begins after a snapshot has another checksum");
}

int main(int argc, char** argv) {
  u64 from = argc > 1 ? std::stoull(argv[1]) : 1, to = argc > 2 ? std::stoull(argv[2]) : 300;
  int bad = 0;
  Totals sum;
  for (u64 seed = from; seed <= to; seed++) try {
      random_run(seed, sum);
    } catch (const std::exception& e) {
      printf("FAIL seed %llu: %s\n", (unsigned long long)seed, e.what());
      if (++bad == 5) break;
    }
  printf("%s %llu random runs: %llu records, %llu faults, %llu elections, %llu runs with one copy alone, %llu records finished by a leader already replaced, %llu disks replaced, %llu runs stopped for good by that\n",
         bad ? "FAIL" : "ok  ", (unsigned long long)(to - from + 1), (unsigned long long)sum.records, (unsigned long long)sum.faults,
         (unsigned long long)sum.takeovers, (unsigned long long)sum.alone, (unsigned long long)sum.stale,
         (unsigned long long)sum.blank_disks, (unsigned long long)sum.stopped);
  for (auto [name, story] : std::initializer_list<std::pair<const char*, void (*)()>>{
           {"old copy cannot lead", old_copy_cannot_lead},
           {"one machine stops", one_machine_stops},
           {"witness may die", witness_may_die},
           {"blank disk waits", blank_disk_waits},
           {"quick blank disk", quick_blank_disk},
           {"unfilled blank disk", unfilled_blank_disk},
           {"two good copies go on", two_good_copies_go_on},
           {"lying disk is refilled", lying_disk_is_refilled},
           {"lying disk is filled from the start", lying_disk_is_filled_from_the_start},
           {"refilled copy remembers", refilled_copy_remembers},
           {"deaf copy does no harm", deaf_copy_does_no_harm},
           {"catches up under load", catches_up_under_load},
           {"slow line carries a record once", slow_line_carries_a_record_once},
           {"leads again afresh", leads_again_afresh},
           {"shares a node", shares_a_node},
           {"restart syncs first", restart_syncs_first},
           {"refusals are reported", refusals_are_reported},
           {"vote survives", vote_survives},
           {"two pasts", two_pasts},
           {"torn end", torn_end},
           {"coming back stops nobody", coming_back_stops_nobody},
           {"last one goes on", last_one_goes_on},
           {"one question is little work", one_question_is_little_work},
           {"frozen leader gives way", frozen_leader_gives_way},
           {"silence everywhere is no death", silence_everywhere_is_no_death},
           {"own sleep is no silence", own_sleep_is_no_silence},
           {"sleeps are excused once", sleeps_are_excused_once},
           {"slow disk leaves time to vote", slow_disk_leaves_time_to_vote},
           {"a bad line to the witness is enough", a_bad_line_to_the_witness_is_enough},
           {"clients at any place", clients_at_any_place}}) try {
      story();
      printf("ok   %s\n", name);
    } catch (const std::exception& e) {
      printf("FAIL %s: %s\n", name, e.what());
      bad++;
    }
  return bad != 0;
}
