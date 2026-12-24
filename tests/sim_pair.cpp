// The failover pair (src/pair.hpp) in the pretend world: two copies, a witness,
// and two clients that write and read back.
//
// Checked after every single event, from outside the code under test:
//   one leader per term; a released record is final, the same everywhere for
//   good; each client's records come out once, in order, unchanged.
// Checked at the end, after everything healed:
//   every write was released, and every machine still up agrees on all of it.
#include "pair.hpp"
#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;
using pair::Msg;
using pair::Pair;
using pair::Say;

namespace {
constexpr u64 kWrites = 60;
constexpr NodeId kClients[]{pair::kFirstClient, pair::kFirstClient + 1};
std::string text(NodeId who, u64 n) { return "client " + std::to_string(who) + " write " + std::to_string(n) + std::string(n % 7 * 9, '.'); }

struct Client : Node {
  explicit Client(NodeId id) : me(id) {}
  NodeId me;
  u64 asked = 0, mine = 0;  // Written so far, and seen released.
  u64 have = 0, before = 0;  // Records read in order.
  std::string wrong;

  void start(World& w, std::string_view) override { wake(w); }
  void receive(World& w, NodeId, std::string_view m) override {
    Msg h;
    memcpy(&h, m.data(), sizeof h);
    if (h.kind != Say::Release) return;
    u64 seq = h.seq;
    pair::each_entry(m.substr(sizeof h), [&](const pair::EntryHead& e, std::string_view data) {
      if (seq++ != have + 1) return;
      have++;
      if (data != text(e.client, e.n)) wrong = "a reader got a changed record";
      if (e.client != me) return;
      if (e.n != mine + 1) wrong = "a reader got its own writes out of order";
      mine = e.n;
    });
    follow(w, false);
  }
  void follow(World& w, bool again) {
    Msg h{};
    h.kind = Say::Follow;
    h.yes = again;
    h.seq = have;
    for (NodeId to : {0u, 1u}) w.send(to, {reinterpret_cast<const char*>(&h), sizeof h});
  }
  void wake(World& w) override {
    if (asked < kWrites) asked++;
    Msg h{};
    h.kind = Say::Submit;
    std::string all(reinterpret_cast<const char*>(&h), sizeof h);
    for (u64 n = mine + 1; n <= std::min(asked, mine + 6); n++) pair::add_entry(all, {0, n, me, u32(text(me, n).size())}, text(me, n));
    for (NodeId to : {0u, 1u})
      if (mine < asked) w.send(to, all);
    follow(w, have == before);  // Nothing new since last time: something was lost, start again from here.
    before = have;
    w.wake_at(w.now() + 60 * kMs);
  }
};

// Who a machine's stored note says may lead. Reads the last state record on its
// disk: a head of size, crc and number 0, then the state with the note at 28.
NodeId note_on(std::string_view disk) {
  NodeId only = pair::kNobody;
  for (size_t at = 0; at + 16 <= disk.size();) {
    u32 size;
    u64 seq;
    memcpy(&size, disk.data() + at, 4);
    memcpy(&seq, disk.data() + at + 8, 8);
    if (size > disk.size() - at - 16) break;
    if (!seq) memcpy(&only, disk.data() + at + 16 + 28, 4);
    at += 16 + size;
  }
  return only;
}

struct Watch {
  std::vector<pair::Entry> final;  // Every record any copy ever released.
  std::array<u64, 2> seen{}, life{};
  std::map<u64, NodeId> leader;
  std::map<NodeId, u64> newest;

  void look(Sim& sim) {
    for (NodeId i : {0u, 1u}) {
      auto* p = sim.node<Pair>(i);
      if (!p) continue;
      if (life[i] != sim.lives(i)) life[i] = sim.lives(i), seen[i] = 0;
      if (p->role() == Pair::Leader) {
        auto [won, fresh] = leader.try_emplace(p->term(), i);
        sim.check(won->second == i, "two leaders in one term");
        if (fresh && std::next(won) == leader.end()) sim.check(p->last() >= final.size(), "a new leader lacks released records");
      }
      if (p->released() > p->last()) return sim.check(false, "released more than it has");
      for (; seen[i] < p->released(); seen[i]++) {
        const auto& e = p->entry(seen[i] + 1);
        if (seen[i] == final.size()) {
          sim.check(e.n == ++newest[e.client], "a client's writes were lost, repeated or out of order");
          sim.check(e.data == text(e.client, e.n), "a record was changed");
          final.push_back(e);
        }
        const auto& f = final[seen[i]];
        sim.check(f.term == e.term && f.n == e.n && f.client == e.client && f.data == e.data, "a released record was replaced");
      }
    }
    for (NodeId c : kClients)
      if (auto* p = sim.node<Client>(c); p && !p->wrong.empty()) sim.check(false, p->wrong);
  }
  void finish(Sim& sim) {
    // If the copy that was leading alone never returns, the other may lack its
    // last records. Refusing to lead is then the right answer.
    for (NodeId dead : {0u, 1u})
      if (!sim.node(dead) && (note_on(sim.disk(dead ^ 1)) == dead || note_on(sim.disk(pair::kWitness)) == dead))
        return sim.check(sim.node<Pair>(dead ^ 1)->role() != Pair::Leader, "it leads without knowing what the lost copy released");
    for (NodeId c : kClients) sim.check(sim.node<Client>(c)->mine == kWrites, "it healed but some writes never finished");
    for (NodeId i : {0u, 1u})
      if (auto* p = sim.node<Pair>(i)) sim.check(p->released() == final.size(), "it healed but a copy is still behind");
  }
};

std::string words(std::string_view t) {
  Msg m;
  if (t.size() < sizeof m) return "?";
  memcpy(&m, t.data(), sizeof m);
  constexpr const char* name[]{"?", "ask", "vote", "append", "confirm", "submit", "follow", "release"};
  std::string s = name[size_t(m.kind) & 7];
  if (m.trial) s += " (trial)";
  if (m.kind == Say::Vote || m.kind == Say::Confirm) s += m.yes ? " yes" : " no";
  s += " term " + std::to_string(m.term) + " seq " + std::to_string(m.seq);
  if (m.kind == Say::Append) s += " released " + std::to_string(m.released) + (m.only == pair::kNobody ? " either" : " only " + std::to_string(m.only));
  if (t.size() > sizeof m) s += " +" + std::to_string(t.size() - sizeof m) + " bytes";
  return s;
}

Scenario scenario(int stays_dead) {
  Scenario s{stays_dead ? "pair, one machine may never return" : "pair", 5, {}, {}, {}};
  s.plan.active = 4 * kSec;
  s.plan.calm = 4 * kSec;
  s.plan.longest = 2 * kSec;
  s.plan.most = 12;
  s.plan.mortal = 0b111;
  s.plan.stays_dead = stays_dead;
  s.body = [plan = s.plan](Sim& sim) {
    sim.describe = words;
    constexpr const char* name[]{"copy 0", "copy 1", "witness"};
    for (NodeId i = 0; i < 3; i++) sim.add(name[i], [i] { return std::make_unique<Pair>(i, pair::Config{}); }, Pair::whole);
    for (NodeId c : kClients) sim.add("client " + std::to_string(c), [c] { return std::make_unique<Client>(c); });
    Watch watch;
    while (sim.step(plan.active + plan.calm)) watch.look(sim);
    if (sim.failure().empty()) watch.look(sim), watch.finish(sim);
  };
  return s;
}

// A chain too rare to meet by chance. The witness is killed while storing "only
// copy 0 may lead", comes back, confirms that note, then loses its machine. If
// it never flushed what it found on restart, the note is gone, and copy 1 can
// lead without records that copy 0 released alone.
Scenario witness_forgets() {
  Scenario s = scenario(0);
  s.name = "pair, witness restarted then lost";
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, u64 n) { return i64(mix(seed, k) % n) * kUs; };
    i64 t = 500 * kMs + r(1, 1'000'000), k = t + 100 * kMs + r(2, 150'000), p = t + 950 * kMs + r(3, 250'000);
    return std::vector<Fault>{{Kill, 1, 0, t, t + kSec, 0, mix(seed, 4)},
                              {Kill, 2, 0, k, k + 150 * kMs, 0, mix(seed, 5)},
                              {Kill, 0, 1, t + 950 * kMs, t + 3 * kSec, 0, 16},
                              {Power, 2, 0, p, p + kMs, 0, mix(seed, 6) / 128 * 128 + 16}};
  };
  return s;
}
// Both copies ask for the vote of one term, and the witness is killed between
// the two. If it did not store its first vote, it gives a second one.
Scenario witness_votes_twice() {
  Scenario s = scenario(0);
  s.name = "pair, witness killed between two votes";
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, u64 n) { return i64(mix(seed, k) % n) * kUs; };
    i64 k = 250 * kMs + r(2, 1500), d = 250 * kMs + r(3, 1500);
    return std::vector<Fault>{{Split, 0, 1, 0, 2 * kSec, 0, 1},                       // Neither hears the other ask.
                              {Kill, 0, 1, 49 * kMs + r(1, 2000), 49 * kMs + r(1, 2000) + 100 * kUs, 0, 16},  // So they lose patience together.
                              {Kill, 2, 0, k, k + 100 * kUs, 0, mix(seed, 4)},
                              {Delay, 1, 2, d, d + 2 * kMs, 3 * kMs, mix(seed, 5)}};
  };
  return s;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  Options o(n, a);
  return explore(scenario(0), o) + explore(scenario(200), o) + explore(witness_forgets(), o) + explore(witness_votes_twice(), o);
}
