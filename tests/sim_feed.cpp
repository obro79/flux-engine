// The exchange (src/venue.hpp) and its feed receiver (src/feed.hpp) in the
// pretend world. Two feed lines, a repair service, two receivers, two traders.
//
// Checked after every event against a book rebuilt from the exchange's log:
//   a receiver uses every change once, in order, and exactly as logged; a
//   snapshot is the true book at its number; prices called good are never
//   older than the receiver's own limit, whatever is lost, late or slow.
// Checked at the end, after everything healed:
//   receivers hold the true book; every command happened once and every report
//   arrived once. If a whole machine died, the exchange may have lost the end of
//   its log. Then a trader may stop instead, but only if it really was told
//   something the log no longer has.
//
// If the disk lies or goes bad, all of that holds too, but for one thing. The log may
// lose the name of a session that was already used, and a machine that starts again may
// have a clock that says less. A later session can then have a lower name, and a receiver
// waits for a higher one. It calls no price good, so it is not wrong, but it has to be
// started again. If clocks jump, the ages of prices mean nothing. All else holds.
#include <map>

#include "feed.hpp"
#include "sim_lines.hpp"
#include "sim_search.hpp"
#include "venue.hpp"
using namespace flux;
using namespace flux::sim;

namespace {
constexpr NodeId kPacer = 0, kWatch = 5, kTrade = 7, kNodes = 9;
constexpr u32 kRoom = 1024, kOrders = 100;

std::atomic<u64> jumps{0}, repairs{0}, stops{0}, stuck{0};
std::atomic<i64> oldest{0};  // Proof that the hard paths were walked.

// On the disk each command has a checksum, as in the real log. That cuts off all that
// comes after the first bad place, says so, and keeps the damaged file.
constexpr size_t kStored = sizeof(u32) + sizeof(Command);
size_t whole(std::string_view disk) {
  size_t at = 0;
  for (std::string one; !(one = disk.substr(at, kStored)).empty() && one.size() == kStored && unguarded(one);) at += kStored;
  return at;
}

// What the log says, worked out from nothing.
struct Truth {
  explicit Truth(Sim& s) : sim(s) {}
  Sim& sim;
  bool lost = false;   // The log lost its end, so read it again.
  bool timed = true;   // Clocks can be trusted, so the ages of prices can too.
  Matcher book{kRoom};
  std::vector<Event> events;
  std::vector<Md> md;
  std::vector<i64> when;  // The true time each change was logged. If a freeze came just before, the time the freeze began.
  std::vector<Command> commands;
  size_t used = 0;
  i64 session = 0, began = 0;
  bool fresh = false;
  std::map<i64, std::vector<Md>> said;  // What each session's log held. A lost machine makes two that disagree.

  void catch_up() {
    if (lost && !sim.node(kExchange)) return;  // Wait until a damaged end has been cut off.
    auto disk = sim.disk(kExchange);
    if (std::exchange(lost, false)) book = Matcher(kRoom), md.clear(), when.clear(), commands.clear(), used = 0;
    for (Command c; disk.size() - used >= kStored;) {  // A full disk may leave a part of one.
      memcpy(&c, disk.data() + used + sizeof(u32), sizeof c);
      used += kStored;
      if (c.act == Act::Begin) {
        session = c.t, began = sim.time();
        fresh = said.try_emplace(session, md).second;  // Not when reading again after a loss.
        continue;
      }
      if (!is_order(c)) continue;
      commands.push_back(c);
      events.clear();
      book.apply(c, events);
      size_t before = md.size();
      add_market_data(events, c.t, md);
      auto& now = said[session];
      if (fresh) now.insert(now.end(), md.begin() + long(before), md.end());
      when.resize(md.size(), sim.time());
    }
  }
};

struct Line : Node {  // The network's copy of one feed line: what it hears, everyone on it hears.
  void start(World&, std::string_view) override {}
  void receive(World& w, NodeId, std::string_view m) override { w.send(kWatch, m), w.send(kWatch + 1, m); }
  void wake(World&) override {}
};
struct Pacer : Node {  // Tells a trader when to send, so that orders are spread over the run.
  u64 n = 0;
  void start(World& w, std::string_view) override { w.wake_at(w.now()); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World& w) override { w.send(kTrade + u32(n++ % 2), "go"), w.wake_at(w.now() + 12 * kMs); }
};
// Both halves of the exchange program: the thread that takes orders, and the one
// that follows the log and answers for missing changes. One program and one
// clock, but questions come in on a second connection, the node kRepair.
struct Exchange : Node, World {
  VenueNode venue{kRoom};
  RepairNode repair{8, kRoom, 9};  // It keeps so few changes that some receivers need a snapshot, and sends that in small parts.
  std::vector<Command> behind;  // Logged, but the second thread has not read it yet.
  World* real = nullptr;
  NodeId asker = 0;

  void start(World& w, std::string_view stored) override {
    real = &w;
    std::string commands;
    for (; !stored.empty(); stored.remove_prefix(kStored)) commands += stored.substr(sizeof(u32), sizeof(Command));
    each_command(commands, [&](const Command& c) { repair.follow(c, true); });
    venue.start(*this, commands);
  }
  void receive(World& w, NodeId from, std::string_view m) override {
    real = &w;
    if (from != kRepair) return venue.receive(*this, from, m);
    memcpy(&asker, m.data(), sizeof asker);
    repair.receive(*this, asker, m.substr(sizeof asker));
    asker = 0;
    for (auto& c : behind) repair.follow(c);
    behind.clear();
  }
  void wake(World& w) override { real = &w, venue.wake(*this); }

  i64 now() override { return real->now(); }
  void send(NodeId to, std::string_view m) override { asker ? real->send(kRepair, std::string(bytes(asker)).append(m)) : real->send(to, m); }
  void wake_at(i64 t) override { real->wake_at(t); }
  void flush() override { real->flush(); }
  void append(std::string_view record) override {
    real->append(guarded(record));
    each_command(record, [&](const Command& c) { behind.push_back(c); });
  }
};
// The second connection. It carries who asked, and brings the answer back.
struct Desk : Node {
  void start(World&, std::string_view) override {}
  void wake(World&) override {}
  void receive(World& w, NodeId from, std::string_view m) override {
    if (from != kExchange) return w.send(kExchange, std::string(bytes(from)).append(m));
    NodeId to;
    memcpy(&to, m.data(), sizeof to);
    w.send(to, m.substr(sizeof to));
  }
};
struct Watcher : FeedNode {
  explicit Watcher(Truth& t) : FeedNode(kRoom), truth(t) {}
  Truth& truth;
  u64 expect = 0;
  void on_change(World&, u64 n, const Md& m) override {
    auto& log = truth.said[session()];
    truth.sim.check(expect && n == expect, "a receiver skipped or repeated a change");
    truth.sim.check(n <= log.size(), "a receiver heard of a change that is not in the log");
    if (n <= log.size()) truth.sim.check(bytes(m) == bytes(log[n - 1]), "a receiver used a change that differs from the log");
    expect = n + 1;
  }
  void on_snapshot(World&, u64 n) override {
    auto& log = truth.said[session()];
    bool same = std::exchange(moves, counts.sessions) == counts.sessions;  // Going back is allowed only when it starts afresh.
    truth.sim.check((n + 1 >= expect || !same) && n <= log.size(), "a snapshot went backwards or past the log");
    if (expect) jumps++;
    expect = n + 1, unproven = true;  // Its parts are from different moments. The books are true once they are good.
  }
  ~Watcher() override { repairs += counts.asked; }
  u64 moves = 0;
  bool unproven = false;
  i64 proven_in = 0;
  void receive(World& w, NodeId from, std::string_view m) override { FeedNode::receive(w, from, m), check_age(); }
  void wake(World& w) override { FeedNode::wake(w), check_age(); }
  // Prices called good may lack the last moments, but only 100 ms of them, and a
  // little more when the two clocks drift apart.
  void check_age() {
    if (!good()) return;
    unproven |= std::exchange(proven_in, session()) != session();  // What the last one said may be lost.
    if (std::exchange(unproven, false)) compare_books(truth.sim, *this, truth.said[session()], next() - 1);
    if (!truth.timed) return;
    bool other = session() != truth.session;
    if (!other && next() > truth.md.size()) return;
    i64 age = truth.sim.time() - (other ? truth.began : truth.when[next() - 1]);
    for (i64 old = oldest; age > old && !oldest.compare_exchange_weak(old, age);) {}
    truth.sim.check(age < 110 * kMs, "a receiver called old prices good");
  }
};
struct Clicker : TraderNode {
  Clicker(Sim& s, NodeId i, u16 who, bool p) : TraderNode(who), sim(s), me(i), luck(s.seed() * 2 + who), power(p) {}
  Sim& sim;
  const NodeId me;
  u64 luck, n = 0;
  bool power, stopped = false;
  std::vector<Command> asked;
  std::vector<Report> told;
  void on_report(World&, const Report& r) override { told.push_back(r); }
  void receive(World& w, NodeId from, std::string_view m) override {
    if (from != kPacer) try {
        return TraderNode::receive(w, from, m);
      } catch (const std::runtime_error&) {
        if (!power) throw;
        stopped = true;  // The exchange lost part of its log and the trader noticed. That is loud, which is all it promises.
      }
    if (stopped || !ready()) return;
    if (asked.size() < kOrders) order(w);
    for (u32 many = sim.wild(me); many-- && asked.size() < 5 * kOrders;) order(w);  // Gone wild: all at once, on top.
  }
  void order(World& w) {
    auto below = [&](u64 k) { return mix(luck, n++) % k; };
    Command c{};
    u64 roll = below(10);
    c.act = roll < 6 ? Act::Limit : roll < 7 ? Act::Ioc : roll < 9 ? Act::Cancel : Act::Replace;
    c.side = u8(below(2));
    c.price = 1000 + u32(below(20)) - (c.side ? 5 : 15);
    c.qty = 1 + u32(below(50));
    c.stock = any_stock(below(1 << 20));
    if (!asked.empty()) {
      const Command& old = asked[asked.size() - 1 - below(std::min<size_t>(asked.size(), 10))];
      c.target = old.id;
      if (c.act >= Act::Cancel && below(20)) c.stock = old.stock;  // Else perhaps the wrong one.
    }
    c.id = submit(w, c);
    asked.push_back(c);
  }
};

void finish(Sim& sim, Truth& truth, bool honest) {
  for (NodeId i : {kWatch, kWatch + 1}) {
    auto* w = sim.node<Watcher>(i);
    if (!honest && w->session() > truth.session) {
      stuck++;
      sim.check(!w->good(), "a receiver calls prices of a session good that is gone");
      continue;
    }
    sim.check(w->good() && w->session() == truth.session && w->next() == truth.md.size() + 1, "it healed but a receiver is still behind");
    if (sim.failure().empty()) compare_books(sim, *w, truth.md, truth.md.size());
  }
  auto& venue = sim.node<Exchange>(kExchange)->venue;
  for (u16 t = 1; t <= 2; t++) {
    auto* c = sim.node<Clicker>(kTrade + t - 1);
    auto& all = venue.reports(t);
    if (c->stopped) {
      stops++;
      sim.check(all.size() < c->told.size() || !std::equal(c->told.begin(), c->told.end(), all.begin(), [](auto& x, auto& y) { return bytes(x) == bytes(y); }), "a trader stopped for no reason");
      continue;
    }
    sim.check(c->asked.size() >= kOrders && !c->waiting(), "it healed but a trader is still waiting");
    size_t n = 0;
    for (auto& x : truth.commands)
      if (x.trader == t) sim.check(x.id == ++n && n <= c->asked.size() && x.price == c->asked[n - 1].price && x.qty == c->asked[n - 1].qty && x.stock == c->asked[n - 1].stock, "a command was lost, repeated or changed");
    sim.check(n == c->asked.size(), "a command was lost");
    sim.check(all.size() == c->told.size(), "a trader has not heard everything");
    for (size_t i = 0; i < std::min(all.size(), c->told.size()); i++) sim.check(bytes(all[i]) == bytes(c->told[i]), "a trader was told something else than the exchange's log says");
  }
}

std::string words(std::string_view m) {
  if (m.size() > 4 && m.size() % 8 == 4) return "for node " + std::to_string(m[0]) + ": " + words(m.substr(4));
  Packet h;
  std::string_view body;
  if (read_packet(m, h, body)) {
    constexpr const char* name[]{"changes from ", "heartbeat, next is ", "snapshot up to ", "asks from ", "asks for a snapshot, has "};
    if (h.spot) return "part of the " + std::string(name[size_t(h.kind)]) + std::to_string(h.first);
    return name[size_t(h.kind)] + std::to_string(h.first) + (h.count ? ", " + std::to_string(h.count) + " of them" : "");
  }
  Command c;
  if (m.size() == sizeof c) return memcpy(&c, m.data(), sizeof c), (c.act == Act::Login ? "login, has report " : "command ") + std::to_string(c.id);
  Report r;
  if (m.size() == sizeof r) return memcpy(&r, m.data(), sizeof r), r.number ? "report " + std::to_string(r.number) : r.what == What::Welcome ? "welcome" : "refused";
  return std::string(m);
}

Scenario scenario(std::string name, u32 kinds, bool power) {
  Scenario s{std::move(name), kNodes, {}, {}, {}};
  s.plan.active = 3 * kSec;
  s.plan.calm = 3 * kSec;
  s.plan.longest = kSec;
  s.plan.most = 12;
  s.plan.mortal = 0b1111110;
  s.plan.liars = 1u << kExchange;
  s.plan.wild = 0b11 << kTrade;
  s.plan.kinds = kinds;
  s.body = [plan = s.plan, power](Sim& sim) {
    sim.describe = words;
    auto checked_inside = [](NodeId from, NodeId to) {
      auto prices = [](NodeId id) { return id == 1 || id == 2 || (id >= kWatch && id < kTrade); };
      return prices(from) || prices(to);
    };
    size_t sent = 0;
    sim.pack = [&, checked_inside](NodeId from, NodeId to, std::string_view m) {
      auto out = checked_inside(from, to) ? std::string(m) : guarded(m);
      return sent = out.size(), out;
    };
    sim.unpack = [&, checked_inside](NodeId from, NodeId to, std::string& m) { return from == kRepair && to >= kWatch ? answered(sim, m, sent) : checked_inside(from, to) || unguarded(m); };
    Truth truth{sim};
    truth.timed = !(plan.kinds & only({Jump}));
    sim.before_loss = [&](NodeId id) { if (id == kExchange) truth.catch_up(), truth.lost = true; };
    sim.add("pacer", [] { return std::make_unique<Pacer>(); });
    sim.add("line A", [] { return std::make_unique<Line>(); });
    sim.add("line B", [] { return std::make_unique<Line>(); });
    sim.add("repair", [] { return std::make_unique<Desk>(); });
    sim.add("exchange", [] { return std::make_unique<Exchange>(); }, [&](std::string_view disk) {
      const size_t good = whole(disk);
      truth.lost |= good < disk.size();
      return good;
    });
    for (int i = 0; i < 2; i++) sim.add("reader " + std::to_string(i), [&] { return std::make_unique<Watcher>(truth); });
    for (u16 i = 1; i <= 2; i++) sim.add("trader " + std::to_string(i), [&, i] { return std::make_unique<Clicker>(sim, kTrade + i - 1, i, power); });
    // After every step, so that `when` is not the time a receiver happened to look.
    while (sim.step(plan.active + plan.calm)) truth.catch_up();
    if (sim.failure().empty()) finish(sim, truth, !(plan.kinds & only({Lie, Rot})));
  };
  return s;
}
// Both receivers sleep through 700 ms of prices and wake to a pile of old ones.
// Shows whether the ages are measured from when a change was logged: no receiver
// was awake to see it.
Scenario both_asleep(u32 kinds) {
  Scenario s = scenario("feed, both receivers frozen at once", kinds, false);
  s.aim = [](u64 seed) {
    i64 t = 500 * kMs + i64(mix(seed) % u64(kSec));
    return std::vector<Fault>{{Freeze, kWatch, 0, t, t + 700 * kMs, 0, seed, false, 0}, {Freeze, kWatch + 1, 0, t, t + 700 * kMs, 0, seed, false, 0}};
  };
  return s;
}
// The exchange starts, its disk forgets the name of that session, and half the time the next
// name is lower. A slow receiver then gets a pile of messages that it must not use, and
// reaches its alarm only after the pile. Its last prices grow old meanwhile.
Scenario pile_of_old_messages(u32 kinds) {
  Scenario s = scenario("feed, a slow receiver and a session that is gone", kinds, true);
  s.aim = [](u64 seed) {
    const i64 t = 500 * kMs + i64(mix(seed, 1) % u64(kSec)), gone = t + 300 * kMs + i64(mix(seed, 2) % u64(50 * kMs));
    return std::vector<Fault>{{Kill, kExchange, 0, t, t + kMs, 0, 1, false, 0},
                              {Lie, kExchange, 0, t, gone + 5 * kMs, 0, 1},
                              {Power, kExchange, 0, gone, gone + kMs, 0, seed},
                              {Slow, kWatch, 0, gone + 5 * kMs, gone + 300 * kMs, 7 * kMs + i64(mix(seed, 3) % u64(6 * kMs)), 1}};
  };
  return s;
}
// A receiver starts again and takes a snapshot in parts. Before it has them all, the exchange
// loses power, and with it changes that some of those parts had included already.
Scenario power_lost_between_parts(u32 kinds) {
  Scenario s = scenario("feed, the log loses its end while a snapshot is on its way", kinds, true);
  s.aim = [](u64 seed) {
    const i64 t = kSec + i64(mix(seed, 1) % u64(kSec)), lost = t + kMs + i64(mix(seed, 2) % u64(3 * kMs));
    return std::vector<Fault>{{Kill, kWatch, 0, t, t + 100 * kUs, 0, 1, false, 0}, {Power, kExchange, 0, lost, lost + 100 * kUs, 0, seed}};
  };
  return s;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  Options o(n, a);
  constexpr u32 kAll = kEverything & ~kBrokenWord, kNoPower = kAll & ~only({Power});
  int bad = 0;
  for (auto& s : {scenario("feed", kNoPower, false), scenario("feed, machines lost too", kAll, true),
                  scenario("feed, the exchange's disk breaks its word", kAll | only({Lie, Rot}), true), pile_of_old_messages(kNoPower | only({Lie, Rot})), scenario("feed, clocks that jump", kNoPower | only({Jump}), false), both_asleep(kNoPower), power_lost_between_parts(kAll)}) {
    bad += explore(s, o);
    if (s.name.ends_with("at once") && !o.seed && o.runs >= 1000 && oldest < 90 * kMs) printf("the ages are measured wrong: nobody used a price near the limit\n"), bad++;
    printf("  receivers asked for %llu repairs and jumped by snapshot %llu times, %llu traders stopped, %llu receivers wait for a session that is gone\n  oldest prices called good: %.1f ms\n\n", (unsigned long long)repairs.exchange(0),
           (unsigned long long)jumps.exchange(0), (unsigned long long)stops.exchange(0), (unsigned long long)stuck.exchange(0), double(oldest.exchange(0)) / 1e6);
  }
  return bad;
}
