// The player (src/day/player.hpp) in the pretend world. It plays made-up tapes into
// the real exchange, on one machine and on two, while that is killed, frozen, slowed
// and cut off.
//
// With one connection for all traders:
//  1. The orders in the final log are the lines of the tape, in the tape's order, each
//     once. So every trade is the one that happens without any fault, and that is
//     checked too, against the matching core run on the tape alone.
// With several connections, where the order between traders is not fixed:
//  2. Each trader's orders are there in the tape's order, each once. And no order comes
//     before one that was answered before it was sent.
// With both:
//  3. What a trader was told is what the final log gives, every byte.
//  4. No line goes out before it is due, and the plan is fixed once.
//  5. When the faults end, the player gets every answer and every report. Unless the
//     two machines had to stop for good, which is judged from their disks.
//
// The way between the player and a machine is like TCP: in order and without holes, or
// it stands still. But two connections know nothing of each other. What was sent on an
// old one can arrive long after a new one was opened, and that is where the bugs are.
#include <map>

#include "day/player.hpp"
#include "pair_files.hpp"
#include "safe.hpp"
#include "sim_lines.hpp"
#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;
using day::Player, day::TapeHead, day::TapeLine;

namespace {
constexpr NodeId kPlayer = 0, kMachine = 1, kNodes = 4;  // The player, two machines, the witness.
constexpr u32 kRoom = 1024, kPeople = 6;
constexpr std::array<u16, 3> kStock{1, 2, kStocks - 1};
std::atomic<u64> takeovers{0}, again{0}, opened{0}, moved{0}, stopped{0}, late{0}, full{0}, snapshots_taken{0};  // Proof that the hard paths were walked.

struct Tape {
  TapeHead head{};
  std::vector<TapeLine> lines;
};
// Orders that depend on each other as much as possible: few prices, few traders, and
// many cancels and replacements of orders that others may just have traded with.
Tape made_up(u64 seed) {
  Tape t;
  u64 n = 0;
  auto below = [&](u64 k) { return mix(seed, 0x7A9E, n++) % k; };
  const u64 standing = below(3) ? below(20) : 0, timed = 60 + below(180);
  i64 at = i64(below(1000)) * kSec;
  t.head.first = at;
  std::vector<u32> made[kPeople + 1];
  for (u64 i = 0; i < standing + timed; i++) {
    TapeLine l{};
    l.trader = u16(1 + below(kPeople)), l.stock = kStock[below(3)], l.side = u8(below(2)), l.qty = 1 + u32(below(50));
    l.price = 1000 + u32(below(8));
    if (i < standing) {
      l.act = u8(Act::PostOnly), l.price += l.side ? 10 : 0;
    } else {
      at += below(4) ? i64(below(3)) * kMs : i64(below(60)) * kMs;  // Often the very same moment.
      if (i > standing) l.due = at;
      else l.due = at = t.head.first;
      constexpr Act kind[]{Act::Limit, Act::Limit, Act::Limit, Act::Ioc, Act::PostOnly, Act::Market, Act::Cancel, Act::Cancel, Act::Replace};
      Act act = kind[below(std::size(kind))];
      auto& mine = made[l.trader];
      if (act >= Act::Cancel && !mine.empty()) l.target = mine[mine.size() - 1 - below(std::min<u64>(mine.size(), 5))];
      l.act = u8(act);
      if (l.target && below(20)) l.stock = t.lines[l.target - 1].stock;  // Else perhaps the wrong one, which is refused.
    }
    if (l.act != u8(Act::Cancel)) made[l.trader].push_back(u32(i + 1));
    t.lines.push_back(l);
  }
  t.head.lines = t.lines.size(), t.head.standing = standing, t.head.last = at;
  return t;
}

// The bytes of one direction of one connection: each part once and in order, or no more.
// An empty part is the end.
struct Envelope {
  NodeId connection;
  u32 n;
};
struct Stream {
  u32 next = 0;
  std::map<u32, std::string> early;
  template <class F>
  void take(u32 n, std::string_view m, F&& f) {
    if (n >= next) early.emplace(n, m);
    for (auto i = early.find(next); i != early.end(); i = early.find(++next)) {
      const std::string part = std::move(i->second);
      early.erase(i);
      f(std::string_view(part));
    }
  }
};
struct Via : World {
  World* real = nullptr;
  std::function<void(World&, NodeId, std::string_view)> forward;
  explicit Via(decltype(forward) f) : forward(std::move(f)) {}
  Via& to(World& w) { return real = &w, *this; }
  i64 now() override { return real->now(); }
  void send(NodeId n, std::string_view m) override { forward(*real, n, m); }
  void wake_at(i64 t) override { real->wake_at(t); }
  void append(std::string_view r) override { real->append(r); }
  void flush() override { real->flush(); }
  void append_part(std::string_view r) override { real->append_part(r); }
  void keep_parts(size_t n) override { real->keep_parts(n); }
  void keep(u64 n, std::string_view all) override { real->keep(n, all); }
  std::string kept(u64 n, size_t from, size_t most) override { return real->kept(n, from, most); }
  void keep_only(const std::vector<u64>& n) override { real->keep_only(n); }
};

struct Machine : Node {  // What venue.cpp and safe.cpp do around the exchange.
  struct Line {
    Stream in;
    u32 sent = 0;
    bool closed = false;
  };
  std::map<NodeId, Line> lines;
  Via out{[this](World& w, NodeId to, std::string_view m) { say(w, to, m); }};
  virtual VenueNode& venue() = 0;
  virtual bool keeps(NodeId from, const Command& c) = 0;
  virtual bool hangs_up() { return false; }  // On everybody.
  virtual u64 forgotten() const { return 0; }  // Of the commands below, the first ones, which it no longer has.
  virtual u64 done() const = 0;  // Commands that have happened here.
  virtual Command command(u64 n) const = 0;
  void say(World& w, NodeId to, std::string_view m) {
    if (to >= kExchange && to < kExchange + 3) return w.send(kMachine + to - kExchange, m);
    if (to < 16 || lines[to].closed) return;  // Nobody listens to the prices.
    w.send(kPlayer, std::string(bytes(Envelope{to, lines[to].sent++})).append(m));
  }
  void close(World& w, NodeId connection) {
    say(w, connection, {});
    lines[connection].closed = true;
  }
  void start(World& w, std::string_view stored) override { venue().start(out.to(w), stored); }
  void tidy(World& w) {
    if (!hangs_up()) return;
    for (auto& [connection, line] : lines)
      if (!line.closed) close(w, connection);
  }
  void wake(World& w) override { venue().wake(out.to(w)), tidy(w); }
  void receive(World& w, NodeId from, std::string_view m) override {
    out.to(w);
    if (from != kPlayer) return venue().receive(out, kExchange + from - kMachine, m), tidy(w);
    Envelope e;
    memcpy(&e, m.data(), sizeof e);
    lines[e.connection].in.take(e.n, m.substr(sizeof e), [&](std::string_view order) {
      if (lines[e.connection].closed) return;
      Command c;
      memcpy(&c, order.data(), sizeof c);
      venue().receive(out, e.connection, order);
      if (!keeps(e.connection, c)) close(w, e.connection);
    });
  }
};
struct Two : Machine {
  SafeVenue node;
  // What the thread that takes snapshots has worked out. Here it is never behind.
  VenueNode shelf{kRoom};
  RepairNode changes{8, kRoom};
  u64 read = 0;
  const i64 every;  // A snapshot so often, or 0 for never.
  i64 due = 0;
  std::function<void()> released;  // Whoever watches reads now. A snapshot of these records lets the machine forget them at once.
  Two(NodeId id, pair::Config c, i64 snapshots) : node(id, c, kRoom, 3), every(snapshots) {}
  void start(World& w, std::string_view stored) override {
    Machine::start(w, stored);
    if (const auto s = node.take_saved()) snapshot::put_into(shelf, s->venue), snapshot::put_into(changes, s->repair);
    read = node.applied(), due = w.now() + every;
  }
  void wake(World& w) override { Machine::wake(w), take_snapshot(w); }
  void receive(World& w, NodeId from, std::string_view m) override { Machine::receive(w, from, m), take_snapshot(w); }
  void take_snapshot(World& w) {
    full += !node.take_refusal().empty();
    if (!every || w.now() < due) return;
    due = w.now() + every;
    if (read == node.applied()) return;
    if (released) released();
    while (read < node.applied()) {
      const Command c = node.command(++read);
      shelf.restore(c), changes.follow(c, true);
    }
    const std::string all = snapshot::pack({{1, 0, read, 0}, snapshot::state_of(shelf), snapshot::state_of(changes), {}});
    out.to(w).keep(read, all);
    node.have_snapshot(out, read, all.size(), crc32(all.data(), all.size()));
    snapshots_taken++;
  }
  u64 forgotten() const override { return node.pair().begin(); }
  VenueNode& venue() override { return node; }
  bool keeps(NodeId from, const Command& c) override { return node.keeps(from, c); }
  bool hangs_up() override { return node.take_lost_lead(); }
  u64 done() const override { return node.applied(); }
  Command command(u64 n) const override { return node.command(n); }
};
// On the disk of one exchange each command has a checksum, as in the real log. That cuts off a
// record of which only a part was written, because the disk was full.
constexpr size_t kStored = sizeof(u32) + sizeof(Command);
size_t whole(std::string_view disk) {
  size_t at = 0;
  for (std::string one; !(one = disk.substr(at, kStored)).empty() && one.size() == kStored && unguarded(one);) at += kStored;
  return at;
}
struct One : Machine {
  struct Venue : VenueNode {
    std::vector<Command> log;
    Venue() : VenueNode(kRoom) {}
    bool put_forward(World& w, const Command& c, std::string_view = {}) override {
      w.append(guarded(bytes(c)));
      log.push_back(c);  // After it, so a kill just before does not leave it here.
      happened(w, c);
      return true;
    }
  } node;
  VenueNode& venue() override { return node; }
  bool keeps(NodeId from, const Command& c) override { return node.logged_in(from, c); }
  void start(World& w, std::string_view disk) override {
    std::string stored;
    for (; !disk.empty(); disk.remove_prefix(kStored)) stored += disk.substr(sizeof(u32), sizeof(Command));
    each_command(stored, [&](const Command& c) { node.log.push_back(c); });
    Machine::start(w, stored);
  }
  u64 done() const override { return node.log.size(); }
  Command command(u64 n) const override { return node.log[n - 1]; }
};
struct Witness : Node {
  pair::Pair node{pair::kWitness, {}};
  Via out{[](World& w, NodeId to, std::string_view m) { w.send(kMachine + to, m); }};
  void start(World& w, std::string_view stored) override { node.start(out.to(w), stored); }
  void wake(World& w) override { node.wake(out.to(w)); }
  void receive(World& w, NodeId from, std::string_view m) override { node.receive(out.to(w), from - kMachine, m); }
};
struct Nobody : Node {
  void start(World&, std::string_view) override {}
  void wake(World&) override {}
  void receive(World&, NodeId, std::string_view) override {}
};

struct Truth {
  Truth(Sim& s, const Tape& t, bool one_way, bool two) : sim(s), tape(t), one(one_way), machines(two ? 2 : 1), sent(t.lines.size()), answered(t.lines.size()) {}
  Sim& sim;
  const Tape& tape;
  const bool one;         // One connection for everybody.
  const NodeId machines;
  std::vector<Command> final;  // Everything that ever happened on any machine.
  std::vector<u32> order;      // The line of each order in it.
  std::vector<std::vector<u32>> lines_of = std::vector<std::vector<u32>>(kPeople + 1);
  std::vector<i64> sent, answered;  // True times, for each line.
  std::vector<Report> told[kPeople + 1];
  u64 done[kPeople + 1]{}, sessions = 0;
  i64 newest_sent = 0;
  struct {
    u64 life = 0, n = 0;
  } seen[2];

  void happens(const Command& c) {
    final.push_back(c);
    sessions += is_session_mark(c);
    if (!is_order(c)) return;
    if (c.trader > kPeople || c.id != done[c.trader] + 1 || c.id > lines_of[c.trader].size()) return sim.check(false, "an order was lost, repeated or put before an older one of its trader");
    const u32 line = lines_of[c.trader][done[c.trader]++];
    const TapeLine& l = tape.lines[line];
    const u32 target = l.target;
    sim.check(c.price == l.price && c.qty == l.qty && c.stock == l.stock && c.act == Act(l.act) && c.side == l.side && c.target == (target ? number(target - 1) : 0), "an order was changed");
    if (one) sim.check(line == order.size(), "the log is not in the tape's order");
    moved += !order.empty() && line < order.back();
    order.push_back(line);
    // Judged by the clock on the wall. Whoever stands before me in the log and was sent
    // after I had my answer has gone ahead of me.
    sim.check(sent[line], "an order that was never sent");
  }
  u64 number(u32 line) const {  // Which command of its trader a line is. Counted here in another way than the player does.
    u64 n = 0;
    for (u32 i = 0; i <= line; i++) n += tape.lines[i].trader == tape.lines[line].trader;
    return n;
  }
  void look() {
    for (NodeId i = 0; i < machines; i++) {
      auto* m = sim.node<Machine>(kMachine + i);
      if (!m) continue;
      auto& [life, n] = seen[i];
      if (life != sim.lives(kMachine + i)) life = sim.lives(kMachine + i), n = m->forgotten();
      if (n > final.size()) return sim.check(false, "a snapshot has orders that never happened");
      for (; n < m->done() && sim.failure().empty(); n++) {
        const Command c = m->command(n + 1);
        if (n == final.size()) happens(c);
        else sim.check(bytes(c) == bytes(final[n]), "what had happened was replaced");
      }
    }
  }
  void judge(bool healed) {
    // Nobody goes ahead of an order that was answered before he was sent.
    i64 latest = 0;
    for (u32 line : order) {
      latest = std::max(latest, sent[line]);
      sim.check(!answered[line] || latest <= answered[line], "an order went ahead of one that had been answered before it was sent");
    }
    Machine* best = nullptr;
    for (NodeId i = 0; i < machines; i++)
      if (auto* m = sim.node<Machine>(kMachine + i); m && m->done() == final.size()) best = m;
    if (!best) return sim.check(!healed, "it healed but no machine has everything");
    for (u16 who = 1; who <= kPeople; who++) {
      const auto& all = best->venue().reports(who);
      for (auto& r : told[who]) sim.check(r.number && r.number <= all.size() && bytes(r) == bytes(all[r.number - 1]), "a trader was told something that is not in the final log");
      sim.check(!healed || told[who].size() == all.size(), "it healed but a report is missing");
    }
    if (!one) return;
    // The same tape in the matching core alone, without machines or faults.
    Matcher book(kRoom);
    std::vector<Event> events;
    u64 n[kPeople + 1]{};
    for (u32 line = 0; line < order.size(); line++) {
      const TapeLine& l = tape.lines[line];
      Command c{};
      c.id = number(line), c.target = l.target ? number(l.target - 1) : 0, c.price = l.price, c.qty = l.qty, c.trader = l.trader, c.act = Act(l.act), c.side = l.side, c.stock = l.stock;
      events.clear();
      book.apply(c, events);
      for (auto& e : events) {
        if (e.what == What::LevelSet) continue;
        const auto& all = best->venue().reports(e.trader);
        if (n[e.trader] == all.size()) return sim.check(false, "a report of a day without faults is missing");
        const Report& r = all[n[e.trader]++];
        sim.check(r.order == e.order && r.request == e.request && r.qty == e.qty && r.price == e.price && r.open == e.open && r.what == e.what && r.why == e.why && r.side == e.side && r.maker == e.maker && r.stock == e.stock,
                  "a fault changed a trade");
      }
    }
  }
};

struct Desk : Player {
  Desk(Truth& t, Config c, bool quick, bool is_wrong, bool left_alone) : Player(t.tape.head, t.tape.lines, c), truth(t), told_at_once(quick), wrong(is_wrong), alone(left_alone), speed(c.speed) {}
  Truth& truth;
  const bool told_at_once;  // A program that dies hangs up. A machine that dies does not.
  const bool wrong, alone;  // `alone`: whatever happens to the others, nothing does to us.
  const u64 speed;
  u64 begins = 0, late_lines = 0;
  i64 day = 0;  // When it begins.
  std::vector<i64> came = std::vector<i64>(truth.tape.lines.size());
  struct Line {
    NodeId number = 0;
    Stream in;
    u32 sent = 0;
    u64 life = 0;
    bool broken = false;
  };
  std::map<u32, Line> line;  // For each way, its connection.
  std::vector<std::string> orders;  // What this call sends, kept back if we are the wrong player.
  bool repeats = false;
  u64 has[kPeople + 1]{};  // How many orders of each trader the exchange had at its last welcome.
  Via out{[this](World& w, NodeId to, std::string_view m) {
    Command c;
    memcpy(&c, m.data(), sizeof c);
    Line& l = line[way_of(to)];
    if (l.number != to) l = {}, l.number = to, l.life = truth.sim.lives(machine(to));
    truth.sim.check(c.act == Act::Login || c.id > has[c.trader], "an order was sent again that the exchange had said it has");
    if (wrong && c.act != Act::Login) return repeats |= !std::exchange(on_time, false), void(orders.emplace_back(m));
    w.send(machine(to), std::string(bytes(Envelope{to, l.sent++})).append(m));
    on_time = false;
  }};
  bool on_time = false;  // The next one is sent for the first time.
  static NodeId machine(NodeId connection) { return kMachine + machine_of(connection); }

  template <class F>
  void with(World& w, F&& f) {
    out.to(w);
    f();
    for (auto& [way, l] : line)
      if (!l.broken && (truth.sim.lives(machine(l.number)) != l.life || !truth.sim.node(machine(l.number))) && told_at_once) l.broken = true, broken(out, l.number);
  }
  void start(World& w, std::string_view stored) override {
    with(w, [&] { Player::start(out, stored); });
  }
  void wake(World& w) override {
    with(w, [&] { Player::wake(out); });
    if (!wrong || orders.empty()) return;
    // The bug this test is there for: after a break, one trader after the other.
    if (repeats) std::stable_sort(orders.begin(), orders.end(), [](auto& a, auto& b) { return reinterpret_cast<const Command*>(a.data())->trader < reinterpret_cast<const Command*>(b.data())->trader; });
    Line& l = line[0];
    for (auto& m : orders) w.send(machine(l.number), std::string(bytes(Envelope{l.number, l.sent++})).append(m));
    orders.clear(), repeats = false;
  }
  void receive(World& w, NodeId, std::string_view m) override {
    Envelope e;
    memcpy(&e, m.data(), sizeof e);
    Line& l = line[way_of(e.connection)];
    if (l.number != e.connection) return;
    with(w, [&] {
      l.in.take(e.n, m.substr(sizeof e), [&](std::string_view part) {
        if (part.empty()) return l.broken = true, broken(out, e.connection);
        Report r;
        memcpy(&r, part.data(), sizeof r);
        if (r.what == What::Welcome) has[r.trader] = std::max(has[r.trader], r.order);
        Player::receive(out, e.connection, part);
      });
    });
  }
  void on_begin(World&, i64 at) override {
    truth.sim.check(!begins++, "the plan was made twice"), day = at;
    for (u32 i = 0; i < truth.tape.head.standing; i++) truth.sim.check(truth.answered[i], "the day began before the orders that wait at its start were answered");
  }
  void on_ready(World& w, size_t i) override {
    // Worked out here too, from the first moment on. So nobody can move the plan later.
    const TapeHead& h = truth.tape.head;
    const i64 plan = i < h.standing ? 0 : day + i64(speed ? double(truth.tape.lines[i].due - h.first) * 1000 / double(speed) : 0);
    truth.sim.check(!came[i] && w.now() >= plan && (i < h.standing || begins), "a line was ready twice, or before it was due");
    came[i] = w.now();
    truth.sim.check(i < h.standing || std::abs(due(i) - plan) <= 1, "the plan was moved");
    if (alone && i >= h.standing) truth.sim.check(w.now() <= plan + kMs, "nothing happened to the player, and it was late");
  }
  void on_first_send(World& w, size_t i) override {
    truth.sim.check(!truth.sent[i], "a line was sent for the first time twice");
    truth.sim.check(came[i] && w.now() >= came[i], "a line was sent before it was due");
    if (i >= truth.tape.head.standing && w.now() > due(i) + kMs) late_lines++;
    truth.sent[i] = truth.sim.time();
    on_time = true;
  }
  void on_report(World&, const Report& r, bool fresh) override {
    auto& all = truth.told[r.trader];
    if (!fresh) return truth.sim.check(r.number <= all.size() && bytes(r) == bytes(all[r.number - 1]), "a repeated report is another one");
    if (r.number != all.size() + 1) return;  // One is missing, and the player has to see it.
    all.push_back(r);
    if (r.request) truth.answered[line_of(r.trader, r.request)] = truth.sim.time();
  }
};

// Could either machine win an election now? Judged from the disks alone.
bool can_go_on(Sim& sim) {
  pair::State at[3];
  for (NodeId i = 0; i < 3; i++)
    pair::each_stored(sim.disk(kMachine + i), [&](u64 what, std::string_view body) {
      if (what == pair::kState || what == pair::kPart) memcpy(&at[i], body.data(), sizeof at[i]);
    });
  for (NodeId i = 0; i < 2; i++)
    for (NodeId voter = 0; voter < 3; voter++) {
      if (voter == i || !sim.node(kMachine + i) || !sim.node(kMachine + voter) || at[i].blank || at[voter].blank) continue;
      const pair::Note &mine = at[i].note, &theirs = at[voter].note;
      if (theirs.allows(i) || (mine.newer_than(theirs) && mine.allows(i))) return true;
    }
  return false;
}

struct Setting {
  bool two = true;      // Machines.
  u32 ways = 1;         // Connections, at most.
  int blank_in_10 = 0;  // How many of ten restarts of a machine bring a new disk.
  int stays_dead = 0;   // How many machines in 1000 never return.
  u32 kinds = ~0u;      // Of trouble.
  bool forgets = false;  // The machines take snapshots, and the log is so small that it is often full.
  bool wrong = false;
  bool calm = false;    // Nothing goes wrong, and so nothing may be late.
  std::vector<Fault> (*aim)(u64) = nullptr;
};
Scenario scenario(std::string name, const Setting set) {
  Scenario s{std::move(name), kNodes, {}, {}, {}};
  s.plan.active = 4 * kSec, s.plan.calm = 4 * kSec, s.plan.longest = kSec, s.plan.most = 12;
  s.plan.stays_dead = set.stays_dead;
  s.plan.kinds &= set.kinds;  // No disk and no clock breaks its word.
  s.plan.mortal = set.two ? 0b1111 : 0b0011;
  // The player is frozen, slowed and cut off like the others. But nobody promises that
  // it survives a kill.
  s.aim = [plan = s.plan, set](u64 seed) {
    auto f = set.calm ? std::vector<Fault>{} : set.aim ? set.aim(seed) : make_faults(seed, plan, kNodes);
    std::erase_if(f, [](const Fault& x) { return x.a == kPlayer && (x.what == Kill || x.what == Power); });
    return f;
  };
  s.body = [set, aim = s.aim, end = s.plan.active + s.plan.calm](Sim& sim) {
    const u64 seed = sim.seed();
    const auto faults = aim(seed);
    const bool alone = std::none_of(faults.begin(), faults.end(), [](const Fault& f) { return f.a == kPlayer && f.what >= Freeze; });
    const Tape tape = made_up(seed);
    // The machines have a checksum on their own lines, and the player's connection has that of TCP.
    size_t sent = 0;
    sim.pack = [&](NodeId from, NodeId to, std::string_view m) {
      auto bytes = from && to ? framed(m) : guarded(m);
      return sent = bytes.size(), bytes;
    };
    sim.unpack = [&](NodeId from, NodeId to, std::string& m) { return from && to ? unframed(sim, m, sent) : unguarded(m); };
    Player::Config c;
    c.ways = set.ways == 1 ? 1 : 2 + u32(mix(seed, 0x3A) % (set.ways - 1));
    c.machines = set.two ? 2 : 1;
    constexpr u64 speeds[]{1000, 1000, 500, 3000, 10'000, 0};
    c.speed = speeds[mix(seed, 0x5B) % std::size(speeds)];
    if (mix(seed, 0x6C) % 4 == 0) c.most = 1 + mix(seed, 0x7D) % 8;
    Truth truth(sim, tape, c.ways == 1, set.two);
    for (u32 i = 0; i < tape.lines.size(); i++) truth.lines_of[tape.lines[i].trader].push_back(i);
    u64 disks = 0;
    auto mend = [&](NodeId i, std::string_view stored) -> size_t {
      if (i < 2 && int(mix(seed, 0xB1A + i, sim.lives(kMachine + i)) % 10) < set.blank_in_10 && sim.lives(kMachine + i)) return disks++, 0;
      return pair::whole(stored);
    };
    sim.add("player", [&] { return std::make_unique<Desk>(truth, c, mix(seed, 0x8E) % 2, set.wrong, alone); });
    for (NodeId i : {0u, 1u}) {
      if (!set.two) {
        if (i) sim.add("nobody", [] { return std::make_unique<Nobody>(); });
        else sim.add("exchange", [] { return std::make_unique<One>(); }, whole);
        continue;
      }
      sim.add("machine " + std::to_string(i), [&, i] {
        pair::Config pc;
        if (sim.lives(kMachine + i) && sim.disk(kMachine + i).empty()) pc.blank = ++disks;
        auto some = [&](u64 which, u64 most) { return mix(seed, 0xF0, which) % most; };
        if (set.forgets) pc.max_bytes = 8000 + some(1, 12'000), pc.keep_bytes = some(2, 8000), pc.part_bytes = 1000 + some(3, 6000), pc.piece = 1500 + some(4, 20'000);
        auto m = std::make_unique<Two>(i, pc, set.forgets ? 20 * kMs + i64(some(5, 130)) * kMs : 0);
        m->released = [&] { truth.look(); };
        return m;
      }, [&, i](std::string_view stored) { return mend(i, stored); });
    }
    if (set.two) sim.add("witness", [] { return std::make_unique<Witness>(); }, [&](std::string_view stored) { return mend(2, stored); });
    else sim.add("nobody else", [] { return std::make_unique<Nobody>(); });
    while (sim.step(end)) truth.look();
    if (!sim.failure().empty()) return;
    auto* desk = sim.node<Desk>(kPlayer);
    bool gone = disks;
    for (NodeId i = 0; i < 3; i++) gone |= !sim.node(kMachine + i);
    const bool stuck = set.two && gone && !can_go_on(sim);
    stopped += stuck;
    if (!stuck) sim.check(desk->finished() && desk->answered() == tape.lines.size() && truth.order.size() == tape.lines.size(), "it healed but the player is still waiting");
    if (sim.failure().empty()) truth.judge(!stuck);
    if (set.calm && desk->ways() == 1 && c.most > 8) sim.check(!desk->late_lines && !desk->again(), "nothing went wrong, and a line was late or sent twice");
    takeovers += truth.sessions ? truth.sessions - 1 : 0, again += desk->again(), opened += desk->opened(), late += desk->late_lines;
  };
  return s;
}
i64 some(u64 seed, u64 which, i64 most) { return i64(mix(seed, 0xA1, which) % u64(most)); }
// Machine 0 leads and is cut off from the other two. What the player sent it is slow to
// arrive. Machine 1 wins, has the newest orders dropped, and dies, and the player never
// reached it. Machine 0 leads again, and only now gets the rest of what was sent on the
// old connection. If it takes that, it goes ahead of what was dropped.
std::vector<Fault> leads_twice(u64 seed) {
  i64 t = kSec + some(seed, 1, 500 * kMs), level = t + 280 * kMs + some(seed, 2, 60 * kMs), dies = level + 60 * kMs + some(seed, 3, 40 * kMs), end = dies + 800 * kMs;
  return {{Delay, 0, 1, t - 20 * kMs, t + 20 * kMs, 1400 * kMs, mix(seed, 4)}, {Split, 1, 2, t, level, 0, 1}, {Split, 1, 3, t, level, 0, 1}, {Kill, 2, 0, dies, end, 0, 1, false, 0},
          {Cut, 0, 1, t + 20 * kMs, end, 0, 1}, {Cut, 0, 2, t - 20 * kMs, end, 0, 1}};
}
// The exchange is slow to get what was sent. The player gives up on the connection and
// opens another one. While its logins come in, one by one, so does the rest of the old one.
std::vector<Fault> two_connections_at_once(u64 seed) {
  std::vector<Fault> f;
  for (i64 k = 0; k < 5; k++) {
    const i64 t = 90 * kMs + k * 400 * kMs + some(seed, u64(k), 100 * kMs);
    f.push_back({Delay, 0, 1, t, t + 100 * kMs + some(seed, u64(k) + 20, 200 * kMs), 60 * kMs + some(seed, u64(k) + 40, 200 * kMs), mix(seed, u64(k))});
  }
  return f;
}
// The first logins are slow to get into the log of both machines, so the player sends them
// again on other connections, and of some of those only the first few arrive. Then it is let
// in, while one trader's second login is still on its way.
std::vector<Fault> logins_on_their_way(u64 seed) {
  const i64 t = 200 * kMs + some(seed, 1, 200 * kMs), end = t + 200 * kMs + some(seed, 2, 300 * kMs);
  return {{Delay, 2, 1, t, end, 100 * kMs + some(seed, 3, 100 * kMs), mix(seed, 4)}, {Lose, 0, 1, t, t + 50 * kMs + some(seed, 5, 100 * kMs), 100, mix(seed, 6)}};
}

// What the pretend world shows too seldom, one step at a time. A way in order and without
// holes never lacks a report, and no late word comes from a connection that was left. The
// player looks all the same, because it can not see what is on the other side.
int by_hand() {
  struct Asked : World {
    i64 t = kSec, alarm = 0;
    std::vector<std::pair<NodeId, Command>> out;
    i64 now() override { return t; }
    void send(NodeId to, std::string_view m) override {
      Command c;
      memcpy(&c, m.data(), sizeof c);
      out.emplace_back(to, c);
    }
    void wake_at(i64 at) override { alarm = at; }
    void append(std::string_view) override {}
    void flush() override {}
  };
  struct Day {
    Asked w;
    std::vector<TapeLine> lines;
    TapeHead head{};
    std::unique_ptr<Player> p;
    NodeId at = 0;
    // Two orders of trader 1 that wait at the start, and the player is on its first connection.
    // `later`: and two timed ones, ten seconds apart.
    explicit Day(Player::Config c = {.machines = 2}, bool later = false) {
      for (u32 i = 0; i < 2; i++) lines.push_back({0, 0, 1000, 5, 0, 0, 1, 1, u8(Act::PostOnly), 0});
      if (later) head.first = kSec, head.last = 11 * kSec;
      for (i64 due : {head.first, head.last})
        if (later) lines.push_back({due, 0, 1000, 5, 0, 0, 1, 1, u8(Act::PostOnly), 0});
      head.lines = lines.size(), head.standing = 2;
      p = std::make_unique<Player>(head, lines, c);
      p->start(w, "");
      at = w.out.back().first;
    }
    void hear(NodeId from, Report r) {
      r.trader = 1, r.magic = kReportMagic;
      p->receive(w, from, bytes(r));
    }
    void welcome(i64 session, u64 taken, u64 reports) {
      Report r{};
      r.what = What::Welcome, r.session = session, r.order = taken, r.request = reports;
      hear(at, r);
    }
    Report answer(u64 n, i64 session, i64 previous) {
      Report r{};
      r.what = What::Accepted, r.number = r.request = r.order = n, r.session = session, r.previous = previous, r.program = p->program();
      return r;
    }
    bool gives_up(std::function<void()> f, std::string_view why) {
      try {
        f();
      } catch (const std::runtime_error& e) {
        return std::string_view(e.what()).find(why) != std::string_view::npos;
      }
      return false;
    }
    void refuse(Why why) {
      Report r{};
      r.what = What::Refused, r.why = why;
      hear(at, r);
    }
    void go_on() {  // To what it does next, and to its newest connection.
      w.t = std::max(w.t, w.alarm);
      p->wake(w);
      at = w.out.back().first;
    }
  };
  int bad = 0;
  auto expect = [&](bool ok, const char* what) {
    if (!ok) bad++, printf("by hand, FAILS: %s\n", what);
  };
  {
    Day d;
    const NodeId first = d.at;
    d.welcome(7, 0, 0), d.go_on();
    expect(d.w.out.size() == 3 && d.w.out.back().second.act == Act::PostOnly && d.w.out.back().second.id == 2, "after the welcome both orders go out");
    d.hear(first, d.answer(2, 7, 7)), d.go_on();
    expect(d.at != first && d.p->answered() == 0 && d.w.out.back().second.id == 0, "report 2 came without report 1. It asks for what follows report 0, on a new connection");
    d.hear(first, d.answer(1, 7, 0));
    expect(d.p->answered() == 0, "it still listens to a connection that it has left");
  }
  {
    Day d;
    d.welcome(7, 0, 0), d.go_on();
    d.hear(d.at, d.answer(1, 7, 0)), d.hear(d.at, d.answer(2, 9, 7));  // Another machine leads by now.
    d.go_on();
    const NodeId last = d.at;
    d.welcome(7, 2, 2);
    expect(!d.p->finished(), "a machine that led before the newest one said that nothing more happened, and was believed");
    d.go_on();
    expect(d.at != last && Player::machine_of(d.at) != Player::machine_of(last), "it stays with a machine that no longer leads");
    d.welcome(9, 2, 2);
    expect(d.p->finished(), "everything is answered and heard, and it does not stop");
  }
  {
    Day d;
    const NodeId first = d.at;
    d.p->wake(d.w);
    d.w.t += kMs, d.refuse(Why::NotLoggedIn);
    expect(d.w.alarm == kSec + 5 * kMs, "refused after 1 ms, it does not knock at the other machine 5 ms after it knocked here");
    d.go_on();
    expect(Player::machine_of(d.at) != Player::machine_of(first) && d.w.out.back().second.act == Act::Login, "refused, and it does not try the other machine");
    d.w.t += 20 * kMs, d.refuse(Why::NotLoggedIn);
    expect(d.w.alarm <= d.w.t, "it knocked long ago, and still does not go on at once");
  }
  {
    Day d({.machines = 2, .most = 1});
    d.welcome(7, 0, 0), d.go_on();
    expect(d.w.out.size() == 2, "one line may be on its way, and it sent two");
    d.hear(d.at, d.answer(1, 7, 0)), d.go_on();
    expect(d.w.out.size() == 3 && d.w.out.back().second.id == 2, "the first is answered, and the second does not go out");
  }
  {
    Day d({.machines = 2}, true);
    d.welcome(7, 0, 0), d.go_on();
    d.hear(d.at, d.answer(1, 7, 0)), d.hear(d.at, d.answer(2, 7, 7));
    d.go_on(), d.hear(d.at, d.answer(3, 7, 7));  // The first timed one. The next is due in ten seconds.
    const NodeId first = d.at;
    const size_t sent = d.w.out.size();
    d.go_on();
    expect(d.w.out.size() == sent + 1 && d.at == first && d.w.out.back().second.act == Act::Login, "nothing was said for a second, and it does not ask whether anybody is there");
    d.go_on();
    expect(d.at != first && d.w.t < 3 * kSec, "it asked and got no answer, and it stays");
  }
  {
    Day d;
    d.welcome(7, 0, 0), d.go_on();
    d.hear(d.at, d.answer(1, 7, 0)), d.hear(d.at, d.answer(2, 7, 7)), d.go_on();
    expect(d.gives_up([&] { d.welcome(7, 1, 1); }, "has lost orders"), "the exchange has lost an order that it had answered, and the player does not say so");
  }
  {
    // More orders than are sent at a time. A line is ready when we came to it, and the
    // exchange may only be blamed for what comes after.
    struct Noted : Player {
      using Player::Player;
      size_t ready = 0;
      void on_ready(World&, size_t) override { ready++; }
    };
    const std::vector<TapeLine> lines(300, TapeLine{0, 0, 1000, 5, 0, 0, 1, 1, u8(Act::PostOnly), 0});
    TapeHead head{};
    head.lines = head.standing = 300;
    for (const char* what : {"nobody is there", "it may go", "only ten may go"}) {
      const bool there = *what != 'n', few = *what == 'o';
      Asked w;
      Noted p(head, lines, Player::Config{.most = few ? 10u : 1000u});
      p.start(w, "");
      Report r{};
      r.what = What::Welcome, r.session = 7, r.trader = 1, r.magic = kReportMagic;
      if (there) p.receive(w, w.out.back().first, bytes(r));
      p.wake(w);
      const size_t sent = w.out.size() - 1;
      expect(sent == (few ? 10 : there ? 256 : 0), what);
      expect(p.ready == (there && !few ? sent : 300), "a line that we have not come to is said to wait for the exchange, or the other way round");
      p.wake(w);
      expect(p.ready == 300, "a line was never ready");
    }
  }
  {
    Day d;
    expect(d.gives_up([&] { d.welcome(7, 1, 1); }, "begins empty"), "the exchange has an order that nobody sent, and the player does not say so");
    expect(d.gives_up([&] { d.refuse(Why::TakenOver); }, "another program"), "another program plays for the same traders, and the player does not say so");
    expect(d.gives_up([&] { d.refuse(Why::UnknownReport); }, "can not go on"), "the exchange does not know the last report, and the player does not say so");
  }
  if (!bad) printf("by hand: passed\n\n");
  return bad;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  Options o(n, a);
  int failed = by_hand();
  constexpr u32 kNoPowerCut = ~(1u << Power);  // One exchange may lose its last second then, and says so. Not a day to play.
  auto count = [&] {
    if (const u64 taken = snapshots_taken.exchange(0)) printf("  %llu snapshots taken, and %llu times orders were dropped because the log was full\n", (unsigned long long)taken, (unsigned long long)full);
    full = 0;
    printf("  %llu takeovers or restarts, %llu connections, %llu lines sent again, %llu orders out of the tape's order, %llu lines late, %llu times stopped for good\n\n", (unsigned long long)takeovers.exchange(0),
           (unsigned long long)opened.exchange(0), (unsigned long long)again.exchange(0), (unsigned long long)moved.exchange(0), (unsigned long long)late.exchange(0), (unsigned long long)stopped.exchange(0));
  };
  for (auto& s : {scenario("player, nothing goes wrong", {.calm = true}),
                  scenario("player, a machine leads twice", {.aim = leads_twice}),
                  scenario("player, two connections at once", {.two = false, .aim = two_connections_at_once}),
                  scenario("player, logins still on their way", {.aim = logins_on_their_way}),
                  scenario("player, one exchange", {.two = false, .kinds = kNoPowerCut}),
                  scenario("player, two machines", {}),
                  scenario("player, one machine may never return", {.stays_dead = 300}),
                  scenario("player, any restart may bring a blank disk", {.blank_in_10 = 3}),
                  scenario("player, the log is often full and forgets", {.forgets = true}),
                  scenario("player, many connections, one exchange", {.two = false, .ways = kPeople, .kinds = kNoPowerCut}),
                  scenario("player, many connections, two machines", {.ways = kPeople}),
                  scenario("player, many connections, any restart may bring a blank disk", {.ways = kPeople, .blank_in_10 = 3})}) {
    failed += explore(s, o);
    count();
  }
  if (o.seed) return failed;
  // A test that can not fail says nothing.
  for (auto& s : {scenario("the wrong player, one exchange", {.two = false, .kinds = kNoPowerCut, .wrong = true}), scenario("the wrong player, two machines", {.wrong = true})}) {
    const Tally t = search(s, o.first, o.runs, o.threads);
    const bool caught = t.failure == "the log is not in the tape's order";
    printf("%s, who sends again trader by trader: %s\n", s.name.c_str(), caught ? ("caught, seed " + std::to_string(t.failed_seed)).c_str() : ("NOT CAUGHT. " + t.failure).c_str());
    failed += !caught;
  }
  return failed;
}
