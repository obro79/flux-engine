// The exchange (src/venue.hpp) and its feed receiver (src/feed.hpp) in the
// pretend world. Two feed lines, a repair service, two receivers, two traders.
//
// Checked after every event against a book rebuilt from the exchange's log:
//   a receiver uses every change once, in order, and exactly as logged; a
//   snapshot is the true book at its number; prices called good are never
//   older than the receiver's own limit (when messages are lost but not late).
// Checked at the end, after everything healed:
//   receivers hold the true book; every command happened once and every report
//   arrived once.
//
//   build/sim_feed          what must hold: programs die, machines do not
//   build/sim_feed power    also lose whole machines, which the exchange does
//                           not claim to survive. Shows what happens then.
//   build/sim_feed late     apply the age limit when messages can be late too
#include "feed.hpp"
#include "sim_search.hpp"
#include "venue.hpp"
using namespace flux;
using namespace flux::sim;

namespace {
constexpr NodeId kPacer = 0, kWatch = 5, kTrade = 7, kNodes = 9;
constexpr u32 kRoom = 1024, kOrders = 100, kLow = 980, kHigh = 1040;

std::atomic<u64> jumps{0}, repairs{0};  // Proof that the hard paths were walked.

// What the log says, worked out from nothing.
struct Truth {
  Truth(Sim& s, bool p) : sim(s), power(p) {}
  Sim& sim;
  bool power;  // The log may shrink.
  Matcher book{kRoom};
  std::vector<Event> events;
  std::vector<Md> md;
  std::vector<i64> when;  // The true time each change was logged.
  std::vector<Command> commands;
  size_t used = 0;
  i64 session = 0;

  void catch_up() {
    auto disk = sim.disk(kExchange);
    if (power && disk.size() < used) book = Matcher(kRoom), md.clear(), when.clear(), commands.clear(), used = 0;
    each_command(disk.substr(used), [&](const Command& c) {
      used += sizeof c;
      if (c.act == Act::Begin) return void(session = c.t);
      commands.push_back(c);
      events.clear();
      book.apply(c, events);
      add_market_data(events, c.t, md);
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
// Reads the exchange's file, being on the same machine.
struct Repair : Node {
  explicit Repair(Truth& t) : truth(t) {}
  Truth& truth;
  std::unique_ptr<RepairNode> node = fresh();
  size_t used = 0;
  static std::unique_ptr<RepairNode> fresh() { return std::make_unique<RepairNode>(8, kRoom); }  // So small that some receivers need a snapshot.
  void start(World& w, std::string_view) override { wake(w); }
  void receive(World& w, NodeId from, std::string_view m) override { node->receive(w, from, m); }
  void wake(World& w) override {  // Up to 2 ms behind.
    auto disk = truth.sim.disk(kExchange);
    if (disk.size() < used) node = fresh(), used = 0;
    each_command(disk.substr(used), [&](const Command& c) { node->follow(c), used += sizeof c; });
    w.wake_at(w.now() + 2 * kMs);
  }
};
struct Watcher : FeedNode {
  explicit Watcher(Truth& t) : truth(t) {}
  Truth& truth;
  u64 expect = 0;
  i64 session = 0;
  void on_change(World&, u64 n, const Md& m) override {
    truth.catch_up();
    truth.sim.check(expect && n == expect, "a receiver skipped or repeated a change");
    truth.sim.check(n <= truth.md.size(), "a receiver heard of a change that is not in the log");
    if (n <= truth.md.size()) truth.sim.check(bytes(m) == bytes(truth.md[n - 1]), "a receiver used a change that differs from the log");
    expect = n + 1;
  }
  void on_snapshot(World&, u64 n) override {
    truth.catch_up();
    if (std::exchange(session, truth.session) != truth.session) expect = 0;  // A new log. Numbers start again.
    truth.sim.check(n + 1 >= expect && n <= truth.md.size(), "a snapshot went backwards or past the log");
    if (n <= truth.md.size()) compare(n);
    if (expect) jumps++;
    expect = n + 1;
  }
  ~Watcher() override { repairs += counts.asked; }
  void compare(u64 n) {
    std::array<std::array<u64, kHigh>, 2> at{};
    for (u64 i = 0; i < n; i++)
      if (auto& m = truth.md[i]; m.kind == MdKind::Level) at[m.side][m.price] = m.qty;
    for (u8 s = 0; s < 2; s++)
      for (u32 p = kLow; p < kHigh; p++) truth.sim.check(qty(s, p) == at[s][p], "a receiver's book is wrong");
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
    if (!asked.empty()) c.target = asked[asked.size() - 1 - below(std::min<size_t>(asked.size(), 10))].id;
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
  truth.catch_up();
  if (truth.power) {  // Less is asked: whatever a receiver calls good must be true.
    for (NodeId i : {kWatch, kWatch + 1})
      if (auto* w = sim.node<Watcher>(i); w->good()) {
        sim.check(w->next() <= truth.md.size() + 1, "a receiver calls prices good that the exchange's log no longer has");
        if (sim.failure().empty()) w->compare(truth.md.size());
      }
    return;
  }
  for (NodeId i : {kWatch, kWatch + 1}) {
    auto* w = sim.node<Watcher>(i);
    sim.check(w->good() && w->next() == truth.md.size() + 1, "it healed but a receiver is still behind");
    if (sim.failure().empty()) w->compare(truth.md.size());
  }
  auto* venue = sim.node<VenueNode>(kExchange);
  for (u16 t = 1; t <= 2; t++) {
    auto* c = sim.node<Clicker>(kTrade + t - 1);
    sim.check(c->asked.size() == kOrders && !c->waiting(), "it healed but a trader is still waiting");
    size_t n = 0;
    for (auto& x : truth.commands)
      if (x.trader == t) sim.check(x.id == ++n && n <= c->asked.size() && x.price == c->asked[n - 1].price && x.qty == c->asked[n - 1].qty, "a command was lost, repeated or changed");
    sim.check(n == c->asked.size(), "a command was lost");
    auto& all = venue->reports(t);
    sim.check(all.size() == c->told.size(), "a trader has not heard everything");
    for (size_t i = 0; i < std::min(all.size(), c->told.size()); i++) sim.check(bytes(all[i]) == bytes(c->told[i]), "a trader was told something else than the exchange's log says");
  }
}

std::string words(std::string_view m) {
  Packet h;
  std::string_view body;
  if (read_packet(m, h, body)) {
    constexpr const char* name[]{"changes from ", "heartbeat, next is ", "snapshot up to ", "asks from ", "asks for a snapshot, has "};
    return name[size_t(h.kind)] + std::to_string(h.first) + (h.count ? ", " + std::to_string(h.count) + " of them" : "");
  }
  Command c;
  if (m.size() == sizeof c) return memcpy(&c, m.data(), sizeof c), (c.act == Act::Login ? "login, has report " : "command ") + std::to_string(c.id);
  Report r;
  if (m.size() == sizeof r) return memcpy(&r, m.data(), sizeof r), r.number ? "report " + std::to_string(r.number) : r.what == What::Welcome ? "welcome" : "refused";
  return std::string(m);
}

Scenario scenario(std::string name, u32 kinds, bool power, bool prompt, std::atomic<i64>& worst) {
  Scenario s{std::move(name), kNodes, {}, {}, {}};
  s.plan.active = 3 * kSec;
  s.plan.calm = 3 * kSec;
  s.plan.longest = kSec;
  s.plan.most = 12;
  s.plan.mortal = 0b1111110;
  s.plan.kinds = kinds;
  s.body = [plan = s.plan, power, prompt, &worst](Sim& sim) {
    sim.describe = words;
    Truth truth{sim, power};
    sim.add("pacer", [] { return std::make_unique<Pacer>(); });
    sim.add("line A", [] { return std::make_unique<Line>(); });
    sim.add("line B", [] { return std::make_unique<Line>(); });
    sim.add("repair", [&] { return std::make_unique<Repair>(truth); });
    sim.add("exchange", [] { return std::make_unique<VenueNode>(kRoom); }, whole);
    for (int i = 0; i < 2; i++) sim.add("reader " + std::to_string(i), [&] { return std::make_unique<Watcher>(truth); });
    for (u16 i = 1; i <= 2; i++) sim.add("trader " + std::to_string(i), [&, i] { return std::make_unique<Clicker>(i, sim.seed() * 2 + i, power); });
    while (sim.step(plan.active + plan.calm)) {
      truth.catch_up();
      for (NodeId i : {kWatch, kWatch + 1}) {
        auto* w = sim.node<Watcher>(i);
        if (!w || !w->good() || w->next() > truth.md.size()) continue;
        i64 age = sim.time() - truth.when[w->next() - 1];
        for (i64 old = worst; age > old && !worst.compare_exchange_weak(old, age);) {}
        if (prompt) sim.check(age < 101 * kMs, "a receiver called old prices good");
      }
    }
    if (sim.failure().empty()) finish(sim, truth);
  };
  return s;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  std::string mode = n > 1 ? a[1] : "";
  bool power = mode == "power", late = mode == "late";
  Options o(n - (power || late), a + (power || late));
  std::atomic<i64> worst{0};
  auto show = [&](const char* when) {
    printf("  receivers asked for %llu repairs and jumped by snapshot %llu times\n  oldest prices called good, %s: %.1f ms\n\n", (unsigned long long)repairs.exchange(0),
           (unsigned long long)jumps.exchange(0), when, double(worst.exchange(0)) / 1e6);
  };
  constexpr u32 kAll = (1u << kTroubles) - 1, kLate = 1u << Delay | 1u << Freeze | 1u << Slow | 1u << Drift;
  if (power) return explore(scenario("feed, machines lost", kAll, true, false, worst), o);
  if (late) return explore(scenario("feed, old prices when messages are late", kLate, false, true, worst), o);
  int bad = explore(scenario("feed, nothing late", kAll & ~kLate & ~(1u << Power), false, true, worst), o);
  show("with loss, cuts and kills");
  bad += explore(scenario("feed", kAll & ~(1u << Power), false, false, worst), o);
  show("with delays, freezes, slow machines and drift too");
  return bad;
}
