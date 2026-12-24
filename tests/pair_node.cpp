// Runs the Pair rules in a small pretend world and breaks everything in it.
//
//   build/pair_node             1000 random runs, then a few fixed stories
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
    bool frozen = false;
    std::vector<std::function<void()>> held;
    bool cut[kNodes] = {};  // One way: from here to there.
    i64 now() override { return town->now_; }
    void send(NodeId to, std::string_view text) override { town->carry(id, to, std::string(text)); }
    void wake_at(i64 t) override {
      u64 number = ++timer, l = life;
      town->at(std::max(t, town->now_), id, [this, number, l] {
        if (number == timer && l == life && node) node->wake(*this);
      });
    }
    void append(std::string_view r) override { disk += r, ends.push_back(disk.size()); }
    void flush() override { safe = disk.size(), ends.clear(); }
  };

  Machine m[kNodes];
  int fuse[kMachines] = {};  // Lose power after this many more steps.
  double lose = 0, repeat = 0;
  i64 slow = kMs;
  std::map<u64, std::pair<u64, u64>> truth;  // number -> what it was the first time anyone released it
  std::map<u64, NodeId> leader;              // term -> who led it
  u64 stale_leads = 0, alone = 0, takeovers = 0;

  explicit Town(u64 seed) : rnd(seed) {
    for (NodeId i = 0; i < kNodes; i++) m[i].town = this, m[i].id = i, boot(i);
  }
  std::mt19937_64 rnd;
  double chance() { return double(rnd() >> 11) * 0x1p-53; }
  i64 between(i64 a, i64 b) { return a + i64(rnd() % u64(b - a + 1)); }
  Pair* copy(NodeId i) { return static_cast<Pair*>(m[i].node.get()); }
  Client* client() { return static_cast<Client*>(m[3].node.get()); }

  void boot(NodeId i, bool rejoin = false) {
    Machine& x = m[i];
    if (x.node) return;
    x.life++;
    x.frozen = false;
    x.held.clear();
    if (i < kMachines) {
      pair::Config c;
      c.rejoin = rejoin;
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
      now_ = e.t;
      if (e.who == kNodes) {
        e.what();
      } else if (m[e.who].frozen) {
        m[e.who].held.push_back(e.what);
      } else {
        run(e.who, e.what);
      }
    }
    now_ = end;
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
    f();
    check(i);
    // The nastiest moments are between two steps, so crash there too.
    if (i < kMachines && fuse[i] && !--fuse[i] && m[i].node) crash(i, true);
  }
  void carry(NodeId from, NodeId to, std::string text) {
    if (from != to && (m[from].cut[to] || chance() < lose)) return;
    for (int n = chance() < repeat ? 2 : 1; n; n--) {
      i64 delay = chance() < 0.01 ? between(0, slow * 100) : between(10'000, slow);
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
};

// Heals everything and expects every record to come out exactly once.
void settle(Town& t) {
  t.lose = t.repeat = 0;
  for (int& f : t.fuse) f = 0;
  t.slow = kMs;
  for (NodeId i = 0; i < kNodes; i++) {
    for (bool& c : t.m[i].cut) c = false;
    if (t.m[i].frozen) t.thaw(i);
    t.boot(i);
  }
  t.go(500 * kMs);
  t.client()->more = false;
  t.go(20'000 * kMs);
  Client& c = *t.client();
  if (c.mine != c.made)
    throw Wrong("stuck: " + std::to_string(c.mine) + " of " + std::to_string(c.made) + " came out after everything healed");
}

struct Totals {
  u64 records = 0, takeovers = 0, alone = 0, stale = 0, faults = 0;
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
    switch (t.rnd() % 10) {
      case 0: t.crash(a, false); break;
      case 1: t.crash(a, true); break;
      case 2: t.m[a].cut[b] = true; break;
      case 3: t.m[a].cut[b] = t.m[b].cut[a] = true; break;
      case 4: t.freeze(a); break;
      case 5: t.thaw(a); break;
      case 6: for (auto& x : t.m) for (bool& c : x.cut) c = false; break;
      case 7: case 8: t.fuse[a] = int(t.between(1, 200)); break;
      default: t.boot(a);
    }
    if (t.rnd() % 3 == 0) t.boot(NodeId(t.rnd() % kMachines));
  }
  settle(t);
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
  t.crash(b, true);
  t.m[b].disk.clear(), t.m[b].safe = 0;
  t.boot(b, true);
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
// A vote must survive a power cut, or one node could elect two leaders.
void vote_survives() {
  for (int cut = 0; cut < 2; cut++) {
    struct Desk : World {
      std::string disk, waiting, reply;
      i64 now() override { return 1; }
      void send(NodeId, std::string_view m) override { reply = m; }
      void wake_at(i64) override {}
      void append(std::string_view r) override { waiting += r; }
      void flush() override { disk += waiting, waiting.clear(); }
    } desk;
    auto ask = [&](Pair& p, NodeId from) {
      pair::Msg m{};
      m.kind = pair::Say::Ask;
      m.term = m.seq = 1;
      p.receive(desk, from, {reinterpret_cast<char*>(&m), sizeof m});
      memcpy(&m, desk.reply.data(), sizeof m);
      return m.yes == 1;
    };
    Pair before(pair::kWitness, {});
    before.start(desk, "");
    expect(ask(before, 0), "a free vote was refused");
    expect(ask(before, 0) && !ask(before, 1), "it voted for two");
    if (cut) desk.waiting.clear();
    std::string stored = desk.disk;
    Pair after(pair::kWitness, {});
    after.start(desk, stored);
    expect(!ask(after, 1), "it forgot its vote");
  }
}
// Both copies wrote different records under the same numbers. Only one of them
// was released, and the other must give way.
void two_pasts() {
  Town t(8);
  NodeId a = wait_leader(t), b = a ^ 1, w = pair::kWitness;
  t.go(500 * kMs);
  t.m[a].cut[b] = t.m[b].cut[a] = t.m[a].cut[w] = t.m[w].cut[a] = true;
  while (t.leader.size() < 2) t.go(kMs);
  while (t.copy(b)->entry(t.copy(b)->last()).term != 2) t.go(kMs);
  t.crash(b, false);
  t.go(300 * kMs);
  t.boot(b);
  u64 at = t.copy(b)->last();  // Where the next leader starts comparing.
  while (t.leader.size() < 3) t.go(kMs);
  expect(t.copy(a)->last() > at && t.copy(a)->entry(at).term != t.copy(b)->entry(at).term, "the story needs two different pasts");
  t.m[a].cut[b] = t.m[b].cut[a] = t.m[a].cut[w] = t.m[w].cut[a] = false;
  t.go(1000 * kMs);
  expect(!t.copy(b)->alone(), "the pair did not form again");
  t.crash(b, true);
  expect(wait_leader(t) == a, "the mended copy could not take over");
  settle(t);
}
void torn_end() {
  Town t(5);
  t.go(1000 * kMs);
  const std::string& disk = t.m[0].disk;
  expect(Pair::whole(disk) == disk.size(), "whole storage was called torn");
  for (size_t n = disk.size() - 200; n < disk.size(); n++) expect(Pair::whole({disk.data(), n}) <= n, "torn storage was called whole");
  std::string bad = disk;
  bad[disk.size() / 2] ^= 1;
  expect(Pair::whole(bad) <= disk.size() / 2, "damage was not noticed");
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
}  // namespace

int main(int argc, char** argv) {
  u64 from = argc > 1 ? std::stoull(argv[1]) : 1, to = argc > 2 ? std::stoull(argv[2]) : 1000;
  int bad = 0;
  Totals sum;
  for (u64 seed = from; seed <= to; seed++) try {
      random_run(seed, sum);
    } catch (const std::exception& e) {
      printf("FAIL seed %llu: %s\n", (unsigned long long)seed, e.what());
      if (++bad == 5) break;
    }
  printf("%s %llu random runs: %llu records, %llu faults, %llu elections, %llu runs with one copy alone, %llu records finished by a leader already replaced\n",
         bad ? "FAIL" : "ok  ", (unsigned long long)(to - from + 1), (unsigned long long)sum.records, (unsigned long long)sum.faults,
         (unsigned long long)sum.takeovers, (unsigned long long)sum.alone, (unsigned long long)sum.stale);
  for (auto [name, story] : std::initializer_list<std::pair<const char*, void (*)()>>{
           {"old copy cannot lead", old_copy_cannot_lead},
           {"one machine stops", one_machine_stops},
           {"witness may die", witness_may_die},
           {"blank disk waits", blank_disk_waits},
           {"lying disk is refilled", lying_disk_is_refilled},
           {"vote survives", vote_survives},
           {"two pasts", two_pasts},
           {"torn end", torn_end},
           {"frozen leader gives way", frozen_leader_gives_way}}) try {
      story();
      printf("ok   %s\n", name);
    } catch (const std::exception& e) {
      printf("FAIL %s: %s\n", name, e.what());
      bad++;
    }
  return bad != 0;
}
