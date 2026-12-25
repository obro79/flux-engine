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
#include <map>

#include "feed.hpp"
#include "sim_search.hpp"
#include "venue.hpp"
using namespace flux;
using namespace flux::sim;

namespace {
constexpr NodeId kPacer = 0, kWatch = 5, kTrade = 7, kNodes = 9;
constexpr u32 kRoom = 1024, kOrders = 100, kLow = 980, kHigh = 1040;
constexpr std::array<u16, 3> kStock{1, 2, kStocks - 1};

std::atomic<u64> jumps{0}, repairs{0}, stops{0};
std::atomic<i64> oldest{0};  // Proof that the hard paths were walked.

// What the log says, worked out from nothing.
struct Truth {
  explicit Truth(Sim& s) : sim(s) {}
  Sim& sim;
  bool lost = false;  // The log lost its end, so read it again.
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
    each_command(disk.substr(used), [&](const Command& c) {
      used += sizeof c;
      if (c.act == Act::Begin) {
        session = c.t, began = sim.time();
        fresh = said.try_emplace(session, md).second;  // Not when reading again after a loss.
        return;
      }
      if (!is_order(c)) return;
      commands.push_back(c);
      events.clear();
      book.apply(c, events);
      size_t before = md.size();
      add_market_data(events, c.t, md);
      auto& now = said[session];
      if (fresh) now.insert(now.end(), md.begin() + long(before), md.end());
      when.resize(md.size(), sim.time());
    });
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
    each_command(stored, [&](const Command& c) { repair.follow(c, true); });
    venue.start(*this, stored);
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
    real->append(record);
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
  void receive(World& w, NodeId from, std::string_view m) override { FeedNode::receive(w, from, m), check_age(); }
  void wake(World& w) override { FeedNode::wake(w), check_age(); }
  // Prices called good may lack the last moments, but only 100 ms of them, and a
  // little more when the two clocks drift apart.
  void check_age() {
    if (!good()) return;
    if (std::exchange(unproven, false)) compare(truth.said[session()], next() - 1);
    bool other = session() != truth.session;
    if (!other && next() > truth.md.size()) return;
    i64 age = truth.sim.time() - (other ? truth.began : truth.when[next() - 1]);
    for (i64 old = oldest; age > old && !oldest.compare_exchange_weak(old, age);) {}
    truth.sim.check(age < 110 * kMs, "a receiver called old prices good");
  }
  void compare(const std::vector<Md>& log, u64 n) {
    std::map<u64, u64> at;
    for (u64 i = 0; i < n; i++)
      if (auto& m = log[i]; m.kind == MdKind::Level) at[Matcher::spot(m.stock, m.side, m.price)] = m.qty;
    size_t there = 0;
    for (u16 stock : kStock)
      for (u8 s = 0; s < 2; s++)
        for (u32 p = kLow; p < kHigh; p++) truth.sim.check(qty(stock, s, p) == at[Matcher::spot(stock, s, p)], "a receiver's book is wrong"), there += qty(stock, s, p) > 0;
    truth.sim.check(there == levels(), "a receiver has a price that nobody asked for");
  }
};
struct Clicker : TraderNode {
  Clicker(u16 who, u64 s, bool p) : TraderNode(who), luck(s), power(p) {}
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
    if (stopped || !ready() || asked.size() == kOrders) return;
    auto below = [&](u64 k) { return mix(luck, n++) % k; };
    Command c{};
    u64 roll = below(10);
    c.act = roll < 6 ? Act::Limit : roll < 7 ? Act::Ioc : roll < 9 ? Act::Cancel : Act::Replace;
    c.side = u8(below(2));
    c.price = 1000 + u32(below(20)) - (c.side ? 5 : 15);
    c.qty = 1 + u32(below(50));
    c.stock = kStock[below(3)];
    if (!asked.empty()) {
      const Command& old = asked[asked.size() - 1 - below(std::min<size_t>(asked.size(), 10))];
      c.target = old.id;
      if (c.act >= Act::Cancel && below(20)) c.stock = old.stock;  // Else perhaps the wrong one.
    }
    c.id = submit(w, c);
    asked.push_back(c);
  }
};

// The log writer cuts a damaged end off: whole commands only, up to the first bad one.
size_t whole(std::string_view disk) {
  size_t at = 0;
  for (Command c; at + sizeof c <= disk.size(); at += sizeof c) {
    memcpy(&c, disk.data() + at, sizeof c);
    if (!c.t || c.magic != kCommandMagic) break;  // A lost sector is zeros at one end or the other.
  }
  return at;
}

void finish(Sim& sim, Truth& truth) {
  for (NodeId i : {kWatch, kWatch + 1}) {
    auto* w = sim.node<Watcher>(i);
    sim.check(w->good() && w->session() == truth.session && w->next() == truth.md.size() + 1, "it healed but a receiver is still behind");
    if (sim.failure().empty()) w->compare(truth.md, truth.md.size());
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
    sim.check(c->asked.size() == kOrders && !c->waiting(), "it healed but a trader is still waiting");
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
  s.plan.kinds = kinds;
  s.body = [plan = s.plan, power](Sim& sim) {
    sim.describe = words;
    Truth truth{sim};
    sim.before_loss = [&](NodeId id) { if (id == kExchange) truth.catch_up(), truth.lost = true; };
    sim.add("pacer", [] { return std::make_unique<Pacer>(); });
    sim.add("line A", [] { return std::make_unique<Line>(); });
    sim.add("line B", [] { return std::make_unique<Line>(); });
    sim.add("repair", [] { return std::make_unique<Desk>(); });
    sim.add("exchange", [] { return std::make_unique<Exchange>(); }, whole);
    for (int i = 0; i < 2; i++) sim.add("reader " + std::to_string(i), [&] { return std::make_unique<Watcher>(truth); });
    for (u16 i = 1; i <= 2; i++) sim.add("trader " + std::to_string(i), [&, i] { return std::make_unique<Clicker>(i, sim.seed() * 2 + i, power); });
    // After every step, so that `when` is not the time a receiver happened to look.
    while (sim.step(plan.active + plan.calm)) truth.catch_up();
    if (sim.failure().empty()) finish(sim, truth);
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
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  Options o(n, a);
  constexpr u32 kAll = (1u << kTroubles) - 1, kNoPower = kAll & ~(1u << Power);
  int bad = 0;
  for (auto& s : {scenario("feed", kNoPower, false), scenario("feed, machines lost too", kAll, true), both_asleep(kNoPower)}) {
    bad += explore(s, o);
    if (s.aim && !o.seed && o.runs >= 1000 && oldest < 90 * kMs) printf("the ages are measured wrong: nobody used a price near the limit\n"), bad++;
    printf("  receivers asked for %llu repairs and jumped by snapshot %llu times, %llu traders stopped\n  oldest prices called good: %.1f ms\n\n", (unsigned long long)repairs.exchange(0),
           (unsigned long long)jumps.exchange(0), (unsigned long long)stops.exchange(0), double(oldest.exchange(0)) / 1e6);
  }
  return bad;
}
