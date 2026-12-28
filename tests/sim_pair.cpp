// The failover pair (src/pair.hpp) in the pretend world: two copies, a witness,
// and two clients that write and read back.
//
// Checked after every single event, from outside the code under test:
//   one leader per term; a released record is final, the same everywhere for
//   good; each client's records come out once, in order, unchanged.
// Checked at the end, after everything healed:
//   every write was released, and every machine still up agrees on all of it.
//   The pair may also have stopped, but only if the notes on the disks say it must.
//
// If one disk of the three breaks its word, then all of this still holds for as long as that
// machine does not decide an election (sim_forget.hpp). If it did, records may be gone.
// Then one thing is left, and that is checked: the two copies never go on with logs that
// differ, and none lets what it has once released be replaced. They agree in the end, or one of
// them has stopped and said why.
// sim_safe.cpp looks at what traders can tell then.
#include "pair.hpp"
#include "sim_forget.hpp"
#include "sim_lines.hpp"
#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;
using pair::Msg;
using pair::Pair;
using pair::Say;

namespace {
constexpr u64 kWrites = 60;
constexpr NodeId kClients[]{pair::kFirstClient, pair::kFirstClient + 1};
thread_local size_t extra = 0;  // Bytes in each record, in the scenario that has large ones.
std::string text(NodeId who, u64 n) { return "client " + std::to_string(who) + " write " + std::to_string(n) + std::string(n % 7 * 9 + extra, '.'); }
std::atomic<u64> forgot{0}, decided{0}, refused{0}, loud{0};  // Proof that the hard paths were walked.

// How a copy forgets, in the scenarios where it does.
struct Forgets {
  u64 every = 0;  // A snapshot after so many records. 0: never, and then nothing is forgotten.
  size_t keep = 0, part = 0, piece = 0;  // See pair::Config.
};
std::atomic<u64> given{0}, older{0};  // Proof that the hard paths were walked.

// A copy and the program around it. What that works out from the records is simply all of them.
// If it ends with an error, it stays down until somebody has looked at it.
struct Copy : Pair {
  const bool& forgot;  // Only then may that happen.
  bool syncs = true;    // If not, its journal is in memory only.
  bool stopped = false;
  bool* refuses = nullptr;  // Set by a start that finds no way to begin. Only a disk that breaks its word may come to that.
  const u64 every, seed;
  int& good;  // So many of the last snapshots on its disk can be used for a start.
  u64 taken = 0;
  std::vector<pair::Entry> past;
  std::vector<pair::Entry>& log;  // Its released log, from record 1. A kill takes nothing of that.
  std::string wrong;
  // What it stores and sends passes through here.
  struct Through : World {
    Copy& copy;
    World& w;
    Through(Copy& c, World& real) : copy(c), w(real) {}
    i64 now() override { return w.now(); }
    void send(NodeId to, std::string_view m) override { w.send(to, m); }
    void wake_at(i64 t) override { w.wake_at(t); }
    void append(std::string_view r) override { w.append(r); }
    void flush() override {
      if (copy.syncs) w.flush();
    }
    void append_part(std::string_view first) override { w.append_part(first); }
    void keep_parts(size_t n) override {
      if (!copy.syncs) w.flush();  // Only for the pretend world, which wants to see that what is left is safe. A lost machine uses nothing of it.
      w.keep_parts(n);
    }
    void keep(u64 seq, std::string_view whole) override { w.keep(seq, whole); }
    std::string kept(u64 seq, size_t from, size_t many) override { return w.kept(seq, from, many); }
    void keep_only(const std::vector<u64>& all) override { w.keep_only(all); }
  };
  // A list that is wrong shows much later, and only if it meets a right one. So each is compared at once
  // with what the released records say.
  struct Checked : Through {
    using Through::Through;
    void send(NodeId to, std::string_view m) override {
      Msg h;
      memcpy(&h, m.data(), sizeof h);
      if (h.kind == Say::Snapshot) {
        m.remove_prefix(sizeof h);
        const auto p = pair::take<pair::Piece>(m);
        if (!p.from) copy.check_lists(p.seal.seq, p.seal.clients, p.seal.reigns, p.seal.log, m);
        m = {m.data() - sizeof p - sizeof h, m.size() + sizeof p + sizeof h};
      }
      w.send(to, m);
    }
    void append_part(std::string_view first) override {
      pair::each_stored(first, [&](u64 what, std::string_view body) {
        if (what != pair::kPart) return;
        const auto p = pair::take<pair::Part>(body);
        copy.check_lists(p.seq, p.clients, p.reigns, p.log, body);
      });
      w.append_part(first);
    }
  };
  // The clients' last numbers, who led, and the running checksum, at record `seq`. A snapshot that just came
  // is not among our records yet. Its lists were checked where they came from.
  void check_lists(u64 seq, u32 clients, u32 reigns, u32 log_sum, std::string_view body) {
    if (wrong.empty()) catch_up();
    if (seq > past.size()) return;
    std::map<NodeId, u64> newest;
    std::vector<pair::Reign> led;
    u32 sum = 0;
    for (u64 i = 0; i < seq; i++) {
      const auto& e = past[i];
      const pair::EntryHead h{e.term, e.n, e.client, u32(e.data.size())};
      sum = crc32(e.data.data(), e.data.size(), crc32(&h, sizeof h, sum));
      newest[e.client] = e.n;
      if (led.empty() || led.back().term != e.term) led.push_back({e.term, i + 1, sum, 0});
    }
    std::map<NodeId, u64> said;
    for (auto& c : pair::take_list<pair::Newest>(body, clients)) said[c.client] = c.n;
    if (said != newest) wrong = "a list of the clients' last numbers is wrong";
    if (pair::take_list<pair::Reign>(body, reigns) != led) wrong = "a list of who led is wrong";
    if (sum != log_sum) wrong = "the checksum of the log is wrong";
  }
  Copy(NodeId i, const pair::Config& c, u64 e, u64 s, int& g, const bool& f, std::vector<pair::Entry>& l) : Pair(i, c), forgot(f), every(e), seed(s), good(g), log(l) {}
  static bool same(const pair::Entry& a, const pair::Entry& b) { return a.term == b.term && a.n == b.n && a.client == b.client && a.data == b.data; }
  void start(World& real, std::string_view stored) override {
    if (stopped) return;
    Through w(*this, real);
    try {
      Pair::start(w, stored);
    } catch (const Sim::NoRoom&) {
      throw;  // That passes. It is no reason for a new disk.
    } catch (const std::runtime_error&) {
      if (!refuses) throw;
      *refuses = true;
      throw StartAgain();
    }
    pair::each_entry(w.kept(taken = begin(), 0, ~size_t(0)), [&](const pair::EntryHead& h, std::string_view data) { past.push_back({h.term, h.n, h.client, std::string(data), 0, 0}); });
    if (past.size() != begin()) wrong = "a copy began with a snapshot of other records";
    for (size_t i = 0; i < std::min(past.size(), log.size()); i++)
      if (!same(past[i], log[i])) return void(wrong = "a snapshot replaced what a copy had released, and nobody says so");
    if (log.size() < past.size()) log = past;
    // As pair::mend_released_log does, up to the newest record that the journal has too.
    size_t end = std::min<size_t>(log.size(), last());
    while (end > begin() && !same(log[end - 1], entry(end))) end--;
    log.resize(end);
    known_released(end);
  }
  void receive(World& real, NodeId from, std::string_view m) override {
    if (stopped) return;
    Checked w(*this, real);
    try {
      Pair::receive(w, from, m), after(w);
    } catch (const StartAgain&) {
      ::given++, good = 1;
      throw;
    } catch (const std::logic_error&) {
      if (!forgot) throw;
      stopped = true, loud++;
    }
  }
  void wake(World& real) override {
    Checked w(*this, real);
    if (!stopped) Pair::wake(w), after(w);
  }
  void catch_up() {
    while (past.size() < released()) {
      past.push_back(entry(past.size() + 1));
      if (past.size() > log.size()) log.push_back(past.back());
      if (!same(past.back(), log[past.size() - 1])) wrong = "what a copy had released was replaced, and nobody says so";
    }
  }
  void after(World& w) {
    catch_up();
    const u64 next = taken + every;
    if (!every || past.size() < next + mix(seed, next) % 6) return;  // Working it out takes a while.
    std::string all;
    for (u64 i = 0; i < next; i++) pair::add_entry(all, {past[i].term, past[i].n, past[i].client, u32(past[i].data.size())}, past[i].data);
    w.keep(taken = next, all);
    have_snapshot(w, next, all.size(), crc32(all.data(), all.size()));
    good++;
  }
};

struct Client : Node {
  Client(Sim& s, NodeId id, const std::vector<pair::Entry>* f) : sim(s), final(f), me(id) {}
  Sim& sim;
  const std::vector<pair::Entry>* final;  // Where to look up what the copies have forgotten. Empty if they never do.
  NodeId me;
  u64 asked = 0, mine = 0;  // Written so far, and seen released.
  u64 have = 0, before = 0;  // Records read in order.
  u64 mine_before = 0;
  std::string wrong;

  void start(World& w, std::string_view) override { wake(w); }
  void receive(World& w, NodeId, std::string_view m) override {
    Msg h;
    memcpy(&h, m.data(), sizeof h);
    if (h.kind != Say::Release) return;
    u64 seq = h.seq;
    if (final && seq > have + 1) {
      if (seq > final->size() + 1) return void(wrong = "a reader was sent past what is final");
      for (; have + 1 < seq; have++) mine += (*final)[have].client == me;
    }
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
    for (NodeId to : {0u, 1u}) w.send(to, pair::bytes_of(h));
  }
  void wake(World& w) override {
    if (asked < kWrites) asked++;
    Msg h{};
    h.kind = Say::Submit;
    std::string all(pair::bytes_of(h));
    // Only the newest while all goes well. If nothing came back, everything that is missing.
    for (u64 n = mine > mine_before ? asked : mine + 1; n <= std::min(asked, mine + 6); n++) pair::add_entry(all, {0, n, me, u32(text(me, n).size())}, text(me, n));
    for (NodeId to : {0u, 1u})
      if (mine < asked) w.send(to, all);
    follow(w, have == before);  // Nothing new since last time: something was lost, start again from here.
    // Gone wild: writes many at once, all of them again and again, and wants to read everything each time.
    if (const u32 many = sim.wild(me)) {
      asked = std::min<u64>(kWrites, asked + many);
      all = pair::bytes_of(h);
      for (u64 n = mine + 1; n <= asked; n++) pair::add_entry(all, {0, n, me, u32(text(me, n).size())}, text(me, n));
      const u64 had = std::exchange(have, 0);
      for (u32 i = 0; i < many / 10; i++) {
        for (NodeId to : {0u, 1u}) w.send(to, all);
        follow(w, true);
      }
      have = had;
    }
    before = have;
    mine_before = mine;
    w.wake_at(w.now() + 60 * kMs);
  }
};

// So many snapshots does a journal count on. It can be fewer than the copy had: a kill can come right
// after it wrote that its log now begins with one from the other copy.
size_t counts_on(std::string_view stored) {
  size_t seals = 0;
  pair::each_stored(stored, [&](u64 what, std::string_view body) {
    if (what == pair::kPart) seals = pair::take<pair::Part>(body).seals;
    if (what == pair::kSeal) seals++;
  });
  return seals;
}

// Could any copy that is up win an election now? Judged from the disks, and from what
// a program remembers only if its disk went bad since it started.
bool can_go_on(Sim& sim) {
  pair::State at[3];
  for (NodeId i = 0; i < 3; i++) {
    const size_t good = pair::each_stored(sim.disk(i), [&](u64 what, std::string_view body) {
      if (what == pair::kState || what == pair::kPart) memcpy(&at[i], body.data(), sizeof at[i]);
    });
    if (auto* p = sim.node<Pair>(i); p && good < sim.disk(i).size()) at[i].note = p->note(), at[i].blank = p->blank();
  }
  auto up = [&](NodeId i) { return sim.node(i) && !sim.node<Copy>(i)->stopped; };
  for (NodeId i = 0; i < 2; i++)
    for (NodeId voter = 0; voter < 3; voter++) {
      if (voter == i || !up(i) || !up(voter) || at[i].blank || at[voter].blank) continue;
      const pair::Note &mine = at[i].note, &theirs = at[voter].note;
      if (theirs.allows(i) || (mine.newer_than(theirs) && mine.allows(i))) return true;
    }
  return false;
}

struct Watch {
  std::vector<pair::Entry> final;  // Every record any copy ever released.
  std::array<u64, 2> seen{}, life{};
  std::map<u64, NodeId> leader;
  std::map<NodeId, u64> newest;
  bool replaced = false;  // A copy got a new, blank disk.
  bool no_witness = false;  // Its disk was damaged. A new one may not vote, so it stays down.
  void look(Sim& sim) {
    for (NodeId i : {0u, 1u}) {
      auto* p = sim.node<Copy>(i);
      if (!p) continue;
      if (!p->wrong.empty()) return sim.check(false, p->wrong);
      if (life[i] != sim.lives(i)) life[i] = sim.lives(i), seen[i] = 0;
      if (p->role() == Pair::Leader) {
        auto [won, fresh] = leader.try_emplace(p->term(), i);
        sim.check(won->second == i, "two leaders in one term");
        if (fresh && std::next(won) == leader.end()) sim.check(p->last() >= final.size(), "a new leader lacks released records");
      }
      if (p->released() > p->last()) return sim.check(false, "released more than it has");
      for (; seen[i] < p->released(); seen[i]++) {
        const auto& e = seen[i] < p->past.size() ? p->past[seen[i]] : p->entry(seen[i] + 1);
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
  // At the end of a run in which records may be gone.
  static void agree(Sim& sim) {
    auto *a = sim.node<Copy>(0), *b = sim.node<Copy>(1);
    if (!a || !b || a->stopped || b->stopped || a->blank() || b->blank()) return;
    for (size_t i = std::min(a->past.size(), b->past.size()); i--;)
      if (auto &x = a->past[i], &y = b->past[i]; x.term != y.term || x.data != y.data) return sim.check(false, "the two logs differ, and nobody says so");
  }
  void finish(Sim& sim) {
    bool lost_one = replaced;
    for (NodeId i = 0; i < 3; i++) lost_one |= !sim.node(i);
    if (lost_one && !can_go_on(sim)) return;
    for (NodeId c : kClients) sim.check(sim.node<Client>(c)->mine == kWrites, "it healed but some writes never finished");
    for (NodeId i : {0u, 1u})
      if (auto* p = sim.node<Pair>(i)) {
        sim.check(p->released() == final.size(), "it healed but a copy is still behind");
        sim.check(!p->blank(), "a new disk was filled but never let in");
      }
  }
};

std::string words(std::string_view t) {
  Msg m;
  if (t.size() < sizeof m) return "?";
  memcpy(&m, t.data(), sizeof m);
  constexpr const char* name[]{"?", "poll", "would", "ask", "vote", "append", "confirm", "submit", "follow", "release", "snapshot", "got"};
  std::string s = name[std::min(size_t(m.kind), std::size(name) - 1)];
  if (m.kind == Say::Would || m.kind == Say::Vote || m.kind == Say::Confirm) s += m.yes ? " yes" : " no";
  s += " term " + std::to_string(m.term) + " seq " + std::to_string(m.seq);
  if (m.kind == Say::Append) s += " released " + std::to_string(m.released) + (m.note.only == pair::kNobody ? " either" : " only " + std::to_string(m.note.only));
  if (m.blank) s += " blank disk";
  if (t.size() > sizeof m) s += " +" + std::to_string(t.size() - sizeof m) + " bytes";
  return s;
}

// Does copy `i` come back with a new, blank disk after its restart number `life`?
using LosesDisk = bool (*)(u64 seed, NodeId i, u64 life);
bool never(u64, NodeId, u64) { return false; }
bool copy_1_at_once(u64, NodeId i, u64 life) { return i == 1 && life == 1; }
bool often(u64 seed, NodeId i, u64 life) { return mix(seed, 0xB1A + i, life) % 10 < 3; }
bool mostly(u64 seed, NodeId i, u64 life) { return mix(seed, 0xB1A + i, life) % 10 < 7; }

Scenario scenario(std::string name, LosesDisk loses_disk = never, int stays_dead = 0, u32 broken = 0, bool forgets = false, bool memory_only = false) {
  Scenario s{std::move(name), 5, {}, {}, {}};
  s.plan.active = 4 * kSec;
  s.plan.calm = 4 * kSec;
  s.plan.longest = kSec;  // Many short faults find the rare bugs 3 times sooner than a few long ones.
  s.plan.most = 20;
  s.plan.mortal = 0b111;
  s.plan.wild = 1u << kClients[0] | 1u << kClients[1];
  s.plan.kinds |= broken;
  s.plan.stays_dead = stays_dead;
  s.body = [plan = s.plan, loses_disk, broken, forgets, memory_only](Sim& sim) {
    sim.describe = words;
    size_t sent = 0;
    sim.pack = [&](NodeId, NodeId, std::string_view m) {
      auto out = framed(m);
      return sent = out.size(), out;
    };
    sim.unpack = [&](NodeId, NodeId, std::string& m) { return unframed(sim, m, sent); };
    Watch watch;
    Forgetful memory(sim, 0, [&](NodeId i) { return sim.node<Pair>(i); });
    u64 disks = 0;
    int good[2]{};
    std::vector<pair::Entry> released[3];
    bool refuses[2]{}, lost[2]{};
    sim.before_loss = [&](NodeId id) {  // Nobody syncs a released log.
      if (id < 2) lost[id] = true;
      if (id < 2) released[id].resize(mix(sim.seed(), 0x5EC + id, sim.lives(id)) % (released[id].size() + 1));
    };
    auto some = [&](u64 which, u64 most) { return mix(sim.seed(), 0xF0, which) % most; };
    const Forgets f = forgets ? Forgets{3 + some(1, 10), some(2, 2) * some(3, 3000), 500 + some(4, 3000), 100 + some(5, 2000)} : Forgets{};
    // What pair.cpp does before the rules see the stored bytes.
    auto mend = [&](NodeId i, std::string_view stored) -> size_t {
      if (i < 2 && sim.lives(i) && loses_disk(sim.seed(), i, sim.lives(i))) return watch.replaced = true, 0;
      // Without syncs nobody can tell what is missing after the loss of a machine, so nothing is used.
      if (i < 2 && std::exchange(lost[i], false) && memory_only) return watch.replaced = true, 0;
      if (i < 2 && std::exchange(refuses[i], false)) return refused++, watch.replaced = true, 0;
      if (pair::damaged(stored)) {  // The program refuses to start, and somebody puts in a new disk. But not for the witness.
        sim.check(broken & only({Lie, Rot}), "a power cut was mistaken for damage");
        refused++;
        watch.replaced = true, watch.no_witness |= i == 2;
        return 0;
      }
      // A snapshot can go bad. Then the one before it has to do, if there is one.
      if (i < 2 && good[i] > 1 && counts_on(stored) > 1 && some(6, 2) && mix(sim.seed(), 0xBAD + i, sim.lives(i)) % 4 == 0) {
        std::string& bytes = sim.snapshots(i).rbegin()->second;
        good[i] = 1;
        bytes[mix(sim.seed(), 0xBAE + i, sim.lives(i)) % bytes.size()] ^= 1;
        older++;
      }
      const size_t whole = pair::whole(stored);
      if (whole < sim.told(i)) {
        sim.check(broken & only({Lie, Rot}), "what was confirmed is gone");
        forgot++;
        memory.forgot(i);
      }
      return whole;
    };
    // --rejoin yes, on any empty disk but the very first. Each gets a name of its own.
    auto make = [&](NodeId i) -> std::unique_ptr<Node> {
      pair::Config c;
      if (i < 2 && sim.lives(i) && sim.disk(i).empty()) c.blank = ++disks, watch.replaced = true;
      if (f.every) c.keep_bytes = f.keep, c.part_bytes = f.part, c.piece = f.piece;
      if (i < 2 && sim.disk(i).empty()) good[i] = 0, released[i].clear();
      auto p = std::make_unique<Copy>(i, c, i < 2 ? f.every : 0, sim.seed() + i, good[i % 2], memory.decided, released[i]);
      if (i < 2 && broken & only({Lie, Rot})) p->refuses = &refuses[i];
      p->stopped = i == 2 && watch.no_witness;
      p->syncs = i == 2 || !memory_only;
      return p;
    };
    constexpr const char* node[]{"copy 0", "copy 1", "witness"};
    for (NodeId i = 0; i < 3; i++) sim.add(node[i], [&make, i] { return make(i); }, [&mend, i](std::string_view stored) { return mend(i, stored); });
    for (NodeId c : kClients) sim.add("client " + std::to_string(c), [&sim, &watch, c, forgets] { return std::make_unique<Client>(sim, c, forgets ? &watch.final : nullptr); });
    while (!memory.decided && sim.step(plan.active + plan.calm)) {
      memory.look();
      if (!memory.decided) watch.look(sim);
    }
    if (memory.decided) {
      decided++;
      while (sim.step(plan.active + plan.calm)) {}
      for (NodeId i : {0u, 1u})
        if (auto* p = sim.node<Copy>(i); p && !p->stopped) p->catch_up(), sim.check(p->wrong.empty(), p->wrong);
      if (sim.failure().empty()) watch.agree(sim);
      return;
    }
    if (sim.failure().empty()) watch.look(sim), watch.finish(sim);
  };
  return s;
}

// A chain too rare to meet by chance. The witness is killed while storing "only
// copy 0 may lead", comes back, confirms that note, then loses its machine. If
// it never flushed what it found on restart, the note is gone, and copy 1 can
// lead without records that copy 0 released alone.
Scenario witness_forgets() {
  Scenario s = scenario("pair, witness restarted then lost");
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
  Scenario s = scenario("pair, witness killed between two votes");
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
// A vote arrives so late that the copy already asks for the next term, while the
// other copy wins that term. If the late vote counted, both would lead.
Scenario late_vote() {
  Scenario s = scenario("pair, a vote from an old term arrives late");
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    i64 vote = 200 * kMs + r(1, 1000), ask = 400 * kMs + r(2, 1500);
    return std::vector<Fault>{{Split, 0, 1, 0, 2 * kSec, 0, 1},                       // Neither hears the other.
                              {Delay, 2, 0, vote, vote + kMs, 500 * kMs, mix(seed, 3)},  // The witness's vote for copy 0 in term 1.
                              {Cut, 0, 2, ask, ask + 150 * kMs, 0, 1}};               // Copy 0's own request in term 2.
  };
  return s;
}
// The note "either" is delayed until after the note "only copy 0", and then copy 0
// dies. If the witness went back to the older note, copy 1 could lead without the
// records that copy 0 released alone.
Scenario late_note() {
  Scenario s = scenario("pair, an old note arrives late");
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    i64 t = 500 * kMs + r(1, 1'000'000), dies = t + 250 * kMs + r(2, 200'000);
    return std::vector<Fault>{{Kill, 1, 0, t, t + kSec, 0, mix(seed, 3)},
                              {Delay, 0, 2, t + 150 * kMs, t + 195 * kMs, 300 * kMs, mix(seed, 4)},
                              {Kill, 0, 1, dies, dies + 2 * kSec, 0, 16}};
  };
  return s;
}
// Copy 0 sends records and loses power before its own disk has them. Copy 1 stores them
// and says so, but that arrives when copy 0 is back, leads again and has given the numbers
// to other records, which copy 1 never gets. If the old answer counted, those would be
// released, and copy 1 would be allowed to lead without them when copy 0 dies.
Scenario late_confirmation() {
  Scenario s = scenario("pair, a confirmation from an old term arrives late");
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    i64 t = 500 * kMs + r(1, 1'000'000), back = t + 70 * kMs, late = back + 200 * kMs + r(2, 60'000), dies = late + r(6, 60'000);
    return std::vector<Fault>{{Power, 0, 1, t, back, 0, mix(seed, 3), true},  // Just before a sync.
                              {Delay, 1, 0, t, back, late - t, mix(seed, 4)},
                              {Split, 0, 1, back, dies + kSec, 0, 1},
                              {Kill, 0, 1, dies, dies + 2 * kSec, 0, mix(seed, 5)}};
  };
  return s;
}
// Copy 0 released records alone, then both copies restart together. Copy 0 wins,
// perhaps with copy 1's own vote, and dies within the next moments. Whatever it
// wrote down first must not let copy 1 lead without those records.
Scenario winner_dies() {
  Scenario s = scenario("pair, a new leader dies at once");
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    i64 t = 500 * kMs + r(1, 1'000'000), back = t + kSec, dies = back + 200 * kMs + r(2, 1500);
    return std::vector<Fault>{{Kill, 1, 0, t, back, 0, mix(seed, 3)},
                              {Kill, 0, 1, back - 200 * kMs, back, 0, mix(seed, 4)},
                              {Kill, 0, 1, dies, dies + 2 * kSec, 0, mix(seed, 5)}};
  };
  return s;
}
// Copy 1 gets a blank disk while the witness is cut off and still says "either".
// Half the leader's messages are lost, and it dies while filling the new disk.
Scenario dies_while_filling() {
  Scenario s = scenario("pair, the leader dies while filling a blank disk", copy_1_at_once);
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    i64 t = 500 * kMs + r(1, 1'000'000), back = t + 10 * kMs, dies = back + r(2, 60'000);
    return std::vector<Fault>{{Split, 0, 2, t - 100 * kMs, dies, 0, 1},
                              {Kill, 1, 0, t, back, 0, mix(seed, 3)},
                              {Lose, 0, 1, back, dies, 500, mix(seed, 4)},
                              {Kill, 0, 1, dies, dies + 2 * kSec, 0, mix(seed, 5)}};
  };
  return s;
}
// Copy 0 leads and is cut off, often from the witness a little later, so that it has
// written "only me" and nobody knows. Copy 1 leads, releases records alone and loses its
// disk. Now copy 0 hears copy 1 again and still believes it leads. Only the witness
// knows better, and that link is still cut. Copy 0 must not let the blank disk in.
// With `forgets`, copy 0 gives it a snapshot. That must not make it count either.
Scenario old_leader_finds_blank_disk(bool forgets = false) {
  Scenario s = scenario(forgets ? "pair, records are forgotten, an old leader finds a blank disk" : "pair, an old leader finds a blank disk", copy_1_at_once, 0, 0, forgets);
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    i64 t = 500 * kMs + r(1, 1'000'000), dies = t + 280 * kMs + r(2, 90'000), back = dies + 5 * kMs;
    const i64 later = mix(seed, 4) % 3 ? 105 * kMs + r(5, 40'000) : 0;
    return std::vector<Fault>{{Split, 0, 1, t, back, 0, 1}, {Split, 0, 2, t + later, back + kSec, 0, 1}, {Kill, 1, 0, dies, back, 0, mix(seed, 3)}};
  };
  return s;
}
// Copy 1's disk is replaced, and most times replaced again while it is being filled.
// What the first new disk said arrives while the second is filled. If the two had
// one name, the second would be let in with holes, and could lead when copy 0 dies.
Scenario disk_replaced_again() {
  Scenario s = scenario("pair, a blank disk is replaced while it is filled", mostly);
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    i64 t = 500 * kMs + r(1, 1'000'000), again = t + 10 * kMs + r(2, 60'000), dies = again + r(3, 120'000);
    return std::vector<Fault>{{Kill, 1, 0, t, t + 5 * kMs, 0, mix(seed, 4)},
                              {Delay, 1, 0, t - 20 * kMs, again, 150 * kMs, mix(seed, 5)},
                              {Delay, 0, 1, t, again, 150 * kMs, mix(seed, 6)},
                              {Kill, 1, 0, again, again + 2 * kMs, 0, mix(seed, 7)},
                              {Split, 0, 2, dies - r(9, 100'000), dies, 0, 1},
                              {Kill, 0, 1, dies, dies + 2 * kSec, 0, mix(seed, 8)}};
  };
  return s;
}
// Copy 0 is cut off from copy 1 and writes "only me". The witness never gets that note, but
// what it said about the one before arrives just now. Then copy 0 dies. If the old answer
// counted, copy 0 would release records alone, and copy 1 could lead without them.
Scenario late_agreement() {
  Scenario s = scenario("pair, an agreement to an old note arrives late");
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    const i64 t = 500 * kMs + r(1, 1'000'000), dies = t + 205 * kMs + r(2, 80'000);
    return std::vector<Fault>{{Split, 0, 1, t, dies + kSec, 0, 1},
                              {Cut, 0, 2, t + 180 * kMs + r(3, 20'000), dies, 0, 1},
                              {Delay, 2, 0, t + 120 * kMs, t + 210 * kMs, 60 * kMs, mix(seed, 4)},
                              {Kill, 0, 1, dies, dies + 2 * kSec, 0, mix(seed, 5)}};
  };
  return s;
}
// Copy 0 hears nobody for a moment, so it does not write "only me". Meanwhile copy 1 may
// restart, lose power or its disk, and what was on its way arrives late. Then copy 0 dies.
// If waiting had cost anything, copy 1 would now lead without records copy 0 released.
Scenario silence_then_death() {
  Scenario s = scenario("pair, the leader hears nobody and then dies", often);
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    const i64 t = 500 * kMs + r(1, 1'000'000), heard = t + 100 * kMs + r(2, 350'000), gone = t + r(3, 400'000), dies = heard - 20 * kMs + r(4, 150'000);
    return std::vector<Fault>{{Split, 0, 1, t + r(5, 30'000), heard + r(6, 60'000), 0, 1},
                              {Split, 0, 2, t + r(7, 30'000), heard + r(8, 60'000), 0, 1},
                              {mix(seed, 9) % 2 ? Kill : Power, 1, 0, gone, gone + r(10, 100'000), 0, mix(seed, 11)},
                              {Delay, 1, 0, t - 20 * kMs, heard, 150 * kMs, mix(seed, 12)},
                              {Lose, 0, 1, heard, dies, 300, mix(seed, 13)},
                              {Kill, 0, 1, dies, dies + 2 * kSec, 0, mix(seed, 14)}};
  };
  return s;
}
// Copy 0 leads and stands still, most times copy 1 as well. When it wakes it listens for a moment before it gives up the
// lead. Meanwhile copy 1 may have won and released records, and it or its messages may be gone again. If
// listening gave copy 0 any right to act, both would now go on with records of their own.
Scenario leader_sleeps() {
  Scenario s = scenario("pair, the leader sleeps and then listens", often);
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    const i64 t = 500 * kMs + r(1, 1'000'000), wakes = t + 380 * kMs + r(2, 500'000), other = mix(seed, 3) % 3 ? t + 180 * kMs + r(4, 600'000) : t + kMs, gone = wakes - 100 * kMs + r(5, 250'000);
    return std::vector<Fault>{{Freeze, 0, 0, t, wakes, 0, mix(seed, 6), false, 0},
                              {Freeze, 1, 0, t, other, 0, mix(seed, 7), false, 0},
                              {Split, 0, 2, wakes - r(8, 100'000), wakes + r(9, 300'000), 0, 1},
                              {Split, 0, 1, t + r(10, 400'000), wakes + r(11, 300'000), 0, 1},
                              {mix(seed, 12) % 2 ? Kill : Power, 1, 0, gone, gone + r(13, 300'000), 0, mix(seed, 14)}};
  };
  return s;
}
// Copy 0 wins with copy 1's vote alone, because the witness is cut off. Copy 1's disk lied,
// and its machine loses power: the vote is gone. Now copy 0 is cut off, and copy 1 wins the
// same term with the vote of the witness. Both have released a record under one number and term.
Scenario forgotten_vote() {
  Scenario s = scenario("pair, a disk forgets the vote that decided", never, 0, only({Lie}));
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    const i64 t = 500 * kMs + r(1, 500'000), dies = t + 200 * kMs + r(2, 100'000), back = dies + 200 * kMs + r(3, 400'000);
    return std::vector<Fault>{{Kill, 0, 0, t, t + 100 * kUs, 0, 1},
                              {Split, 0, 2, t, back, 0, 1},
                              {Split, 1, 2, t, dies, 0, 1},
                              {Lie, 1, 0, t, dies + 50 * kMs, 0, 1},
                              {Power, 1, 0, dies, dies + 3 * kMs, 0, mix(seed, 5)},
                              {Split, 0, 1, dies, back, 0, 1}};
  };
  return s;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  Options o(n, a);
  int failed = 0;
  u64 number = 0;
  // Enough runs to find every bug in tests/pair_bugs.py, unless --runs says otherwise.
  auto look = [&](const Scenario& s, u64 runs) {
    if (++number < o.from) return;
    Options mine = o;
    if (std::none_of(a, a + n, [](const char* x) { return std::string(x) == "--runs"; })) mine.runs = runs;
    failed += explore(s, mine);
  };
  look(witness_forgets(), 20'000);
  look(witness_votes_twice(), 20'000);
  look(late_vote(), 20'000);
  look(late_note(), 20'000);
  look(late_confirmation(), 20'000);
  look(winner_dies(), 20'000);
  look(dies_while_filling(), 20'000);
  look(old_leader_finds_blank_disk(), 20'000);
  look(disk_replaced_again(), 20'000);
  look(late_agreement(), 20'000);
  look(silence_then_death(), 20'000);
  look(leader_sleeps(), 20'000);
  look(forgotten_vote(), 20'000);
  look(scenario("pair"), 100'000);
  look(scenario("pair, one machine may never return", never, 200), 100'000);
  look(scenario("pair, any restart may bring a blank disk", often), 100'000);
  look(scenario("pair, clocks that jump", never, 0, only({Jump})), 50'000);
  look(scenario("pair, one disk breaks its word", never, 0, only({Lie, Rot})), 100'000);
  look(scenario("pair, records are forgotten", never, 0, 0, true), 100'000);
  look(scenario("pair, records are forgotten, one machine may never return", never, 200, 0, true), 50'000);
  look(scenario("pair, records are forgotten, any restart may bring a blank disk", often, 0, 0, true), 100'000);
  look(scenario("pair, records are forgotten, one disk breaks its word", never, 0, only({Lie, Rot}), true), 50'000);
  look(old_leader_finds_blank_disk(true), 20'000);
  look(scenario("pair, stored in memory only", never, 0, 0, false, true), 50'000);
  look(scenario("pair, records are forgotten, stored in memory only", never, 0, 0, true, true), 50'000);
  if (number < o.from) return puts("there are not so many scenarios"), 2;
  printf("  %llu snapshots given to the other copy, %llu starts from the older of two\n", (unsigned long long)::given, (unsigned long long)older);
  printf("  %llu times a node came back without what it had confirmed, %llu times it then decided an election, %llu times a copy stopped because of that,\n  %llu times a node refused to start with a damaged disk\n", (unsigned long long)forgot, (unsigned long long)decided, (unsigned long long)loud, (unsigned long long)refused);
  return failed;
}
