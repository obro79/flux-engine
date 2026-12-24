// The exchange on two machines (src/safe.hpp) in the pretend world: two machines,
// the witness, three traders of which one also has a second program that takes
// over from the first, and a price follower on two lines.
//
// Five things are always true. The truth is worked out here, from released
// records alone, with a book so simple that it is plainly right.
//  1. A report that a trader sees is in the final log: same number, same content.
//  2. Every command is done once, as it was sent, and only for the newest program.
//     A program that was let in is in the log, and nothing of an older one follows.
//  3. Both machines have the same records, reports, changes and book, record by
//     record, and those are the simple book's.
//  4. A follower uses every change once and in order, across takeovers, and prices
//     it calls good are never older than its own limit.
//  5. When the faults end, everybody gets every answer. Or the pair may have
//     stopped for good, but only if the notes on the disks say that it must.
#include <list>
#include <map>
#include <set>

#include "feed.hpp"
#include "safe.hpp"
#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;
using pair::Pair;

namespace {
constexpr NodeId kPacer = 0, kWatch = 7, kTrade = 8, kNodes = 12;
constexpr u32 kRoom = 1024, kOrders = 40;
constexpr u16 kWho[]{1, 2, 3, 1};  // Whom each trader program works for.
std::atomic<u64> takeovers{0}, replaced{0}, stopped{0}, jumps{0};  // Proof that the hard paths were walked.
std::atomic<i64> oldest{0};

template <class T>
bool same(const T& a, const T& b) { return bytes(a) == bytes(b); }

// Knows only what the traders here send. Oldest order first.
struct Book {
  struct Order {
    u64 id;
    u16 trader;
    u8 side;
    u32 price, open;
  };
  std::list<Order> all;
  std::vector<Event> out;
  std::map<std::pair<u8, u32>, std::pair<u64, u32>> levels() const {
    std::map<std::pair<u8, u32>, std::pair<u64, u32>> m;
    for (auto& o : all) m[{o.side, o.price}].first += o.open, m[{o.side, o.price}].second++;
    return m;
  }
  void level(u8 side, u32 price) {
    auto [qty, n] = levels()[{side, price}];
    out.push_back({0, 0, qty, price, n, 0, What::LevelSet, Why::None, side, false});
  }
  void apply(const Command& c) {
    out.clear();
    if (c.act == Act::Cancel) {
      auto o = std::find_if(all.begin(), all.end(), [&](auto& x) { return x.trader == c.trader && x.id == c.target; });
      if (o == all.end()) return void(out.push_back({c.target, c.id, c.qty, c.price, 0, c.trader, What::Rejected, Why::UnknownOrder, c.side, false}));
      Order was = *o;
      all.erase(o);
      out.push_back({was.id, c.id, was.open, was.price, 0, was.trader, What::Canceled, Why::Asked, was.side, false});
      return level(was.side, was.price);
    }
    Order in{c.id, c.trader, c.side, c.price, c.qty};
    out.push_back({in.id, c.id, c.qty, in.price, in.open, in.trader, What::Accepted, Why::None, in.side, false});
    Why stop = c.act == Act::Limit ? Why::None : Why::NoMoreToTrade;
    for (u32 at = 0;;) {  // `at`: the price being traded at, until it was reported.
      auto best = all.end();
      for (auto o = all.begin(); in.open && o != all.end(); ++o)
        if (o->side != in.side && (in.side ? o->price >= in.price : o->price <= in.price) && (best == all.end() || (in.side ? o->price > best->price : o->price < best->price))) best = o;
      if (at && (best == all.end() || best->price != at)) level(in.side ^ 1, at);
      if (best == all.end()) break;
      if (best->trader == in.trader) {
        if (at == best->price) level(in.side ^ 1, at);
        stop = Why::OwnOrder;
        break;
      }
      at = best->price;
      u32 n = std::min(in.open, best->open);
      in.open -= n, best->open -= n;
      out.push_back({best->id, 0, n, at, best->open, best->trader, What::Traded, Why::None, best->side, true});
      out.push_back({in.id, 0, n, at, in.open, in.trader, What::Traded, Why::None, in.side, false});
      if (!best->open) all.erase(best);
    }
    if (!in.open) return;
    if (stop != Why::None) return void(out.push_back({in.id, 0, in.open, in.price, 0, in.trader, What::Canceled, stop, in.side, false}));
    all.push_back(in);
    level(in.side, in.price);
  }
};

// The way out, with other addresses on the envelopes.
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
};
// As with TCP, each life of a trader's program has a connection of its own, so a
// late answer to the program before it does not reach it. A message starts with
// the number of that life. The exchange sees connection 16 + 4 * life + trader.
u32 life_in(std::string_view m) {
  u32 n;
  return memcpy(&n, m.data(), sizeof n), n;
}
std::string in_life(u32 life, std::string_view m) { return std::string(bytes(life)).append(m); }

// One machine: the thread that takes orders, and the one that answers for missing
// changes. That one reads the released log a little later.
struct Machine : Node {
  SafeVenue venue;
  RepairNode repair{8, kRoom};  // It keeps so few changes that a follower sometimes needs a snapshot.
  u64 read = 0;
  Via out{[](World& w, NodeId to, std::string_view m) { to < 16 ? w.send(to, m) : w.send(kTrade + to % 4, in_life((to - 16) / 4, m)); }};
  Machine(NodeId id, pair::Config c) : venue(id, c, kRoom) {}
  void start(World& w, std::string_view stored) override { venue.start(out.to(w), stored); }
  void wake(World& w) override { venue.wake(out.to(w)); }
  void receive(World& w, NodeId from, std::string_view m) override {
    if (from >= kTrade) return venue.receive(out.to(w), 16 + 4 * life_in(m) + from - kTrade, m.substr(4));
    if (from != kRepair) return venue.receive(out.to(w), from, m);
    repair.receive(w, kRepair, m);
    while (read < venue.applied()) {
      Command c = venue.command(++read);
      repair.follow(c, c.t != venue.mine());
    }
  }
};
struct Witness : Node {  // The pair counts its nodes from 0.
  Pair node{pair::kWitness, {}};
  Via out{[](World& w, NodeId to, std::string_view m) { w.send(to + kExchange, m); }};
  void start(World& w, std::string_view stored) override { node.start(out.to(w), stored); }
  void wake(World& w) override { node.wake(out.to(w)); }
  void receive(World& w, NodeId from, std::string_view m) override { node.receive(out.to(w), from - kExchange, m); }
};
struct Relay : Node {  // One feed line, or the way to both repair services.
  void start(World&, std::string_view) override {}
  void wake(World&) override {}
  void receive(World& w, NodeId from, std::string_view m) override {
    if (from != kWatch) return w.send(kWatch, m);
    w.send(kExchange, m), w.send(kExchange + 1, m);
  }
};
struct Pacer : Node {  // Tells a trader when to send, so that orders are spread over the run.
  u32 n = 0;
  void start(World& w, std::string_view) override { w.wake_at(w.now()); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World& w) override { w.send(kTrade + n % 4, bytes(n)), n++, w.wake_at(w.now() + 12 * kMs); }
};

struct Truth {
  explicit Truth(Sim& s) : sim(s) {}
  Sim& sim;
  std::vector<std::string> final;  // Every record any machine ever released.
  Book book;
  std::vector<Md> md;
  std::vector<i64> when;  // The true time each change was released.
  std::vector<Report> reports[4];
  std::map<i64, std::vector<Command>> asked[4];  // What each program sent.
  i64 program[4]{}, session = 0;
  u64 done[4]{}, sessions = 0;
  std::set<i64> gone;  // Programs that were replaced.
  struct Seen {
    u64 life = 0, records = 0, reports[4]{};
  } seen[2];

  void happens(const Command& c) {
    if (c.trader == 0) return void((session = c.t, sessions++));
    if (c.act == Act::Login) {
      if (c.program == program[c.trader] || gone.contains(c.program)) return;
      gone.insert(program[c.trader]);
      program[c.trader] = c.program;
      return;
    }
    sim.check(c.program == program[c.trader], "a command came after its program was replaced");
    auto& sent = asked[c.trader][c.program];
    auto s = std::find_if(sent.begin(), sent.end(), [&](auto& x) { return x.id == c.id; });
    sim.check(c.id == ++done[c.trader], "a command was lost or repeated");
    sim.check(s != sent.end() && s->price == c.price && s->qty == c.qty && s->act == c.act && s->target == c.target, "a command was changed");
    book.apply(c);
    for (auto& e : book.out) {
      if (e.what == What::LevelSet) continue;
      auto& all = reports[e.trader];
      all.push_back({all.size() + 1, c.t, e.order, e.request, e.request ? c.program : 0, e.qty, session, all.empty() ? 0 : all.back().session, e.price, e.open, e.trader, e.what, e.why, e.side, e.maker, kReportMagic});
    }
    add_market_data(book.out, c.t, md);
    when.resize(md.size(), sim.time());
  }
  void look() {  // After every event.
    for (NodeId i : {0u, 1u}) {
      auto* m = sim.node<Machine>(kExchange + i);
      if (!m) continue;
      auto& [life, records, told] = seen[i];
      if (life != sim.lives(kExchange + i)) seen[i] = {sim.lives(kExchange + i), 0, {}};
      auto& v = m->venue;
      if (records == v.applied()) continue;
      bool began = false;
      for (; records < v.applied(); records++) {
        auto& data = v.pair().entry(records + 1).data;
        if (records == final.size()) {
          const Command c = v.command(records + 1);
          sim.check(records ? c.t > last_t : c.trader == 0, "the clock went back, or a log without a first session");
          last_t = c.t, began = c.trader == 0;
          final.push_back(data);
          happens(c);
        }
        sim.check(final[records] == data, "a released record was replaced");
      }
      for (u16 t = 1; t <= 3; t++) {
        auto& mine = v.reports(t);
        sim.check(mine.size() <= reports[t].size(), "a machine has a report too many");
        for (; told[t] < mine.size() && told[t] < reports[t].size(); told[t]++) sim.check(same(mine[told[t]], reports[t][told[t]]), "a machine has a wrong report");
      }
      if (records < final.size()) continue;
      for (u16 t = 1; t <= 3; t++) sim.check(v.reports(t).size() == reports[t].size(), "a machine lacks a report");
      sim.check(v.changes() == md.size() && v.session() == session, "a machine counts changes or sessions differently");
      if (began) compare(v), takeovers += sessions > 1;
    }
  }
  void compare(const SafeVenue& v) {  // Slow, so only now and then.
    auto want = book.levels();
    v.book().each_level([&](u8 s, u32 p, u64 qty, u32 n) {
      auto at = want.find({s, p});
      sim.check(at != want.end() && at->second == std::pair(qty, n), "a machine's book is wrong");
      if (at != want.end()) want.erase(at);
    });
    sim.check(want.empty(), "a machine's book lacks an order");
  }
  i64 last_t = 0;
};

struct Watcher : FeedNode {
  explicit Watcher(Truth& t) : truth(t) {}
  Truth& truth;
  u64 expect = 0;
  void on_change(World&, u64 n, const Md& m) override {
    truth.sim.check(expect && n == expect, "the follower skipped or repeated a change");
    truth.sim.check(n <= truth.md.size() && same(m, truth.md[n - 1]), "the follower used a change that was not released");
    expect = n + 1;
  }
  void on_snapshot(World&, u64 n) override {
    truth.sim.check(n + 1 >= expect && n <= truth.md.size(), "a snapshot went backwards or past the log");
    if (n <= truth.md.size()) compare(n);
    if (expect) jumps++;
    expect = n + 1;
  }
  void receive(World& w, NodeId from, std::string_view m) override { FeedNode::receive(w, from, m), check_age(); }
  void wake(World& w) override { FeedNode::wake(w), check_age(); }
  void check_age() {
    if (!good() || next() > truth.md.size()) return;
    i64 age = truth.sim.time() - truth.when[next() - 1];  // Of the first change it does not know.
    for (i64 old = oldest; age > old && !oldest.compare_exchange_weak(old, age);) {}
    truth.sim.check(age < 110 * kMs, "the follower called old prices good");
  }
  void compare(u64 n) {
    std::map<std::pair<u8, u32>, u64> at;
    for (u64 i = 0; i < n; i++)
      if (auto& m = truth.md[i]; m.kind == MdKind::Level) at[{m.side, m.price}] = m.qty;
    for (auto& [where, total] : at) truth.sim.check(qty(where.first, where.second) == total, "the follower's book is wrong");
  }
};
struct Clicker : TraderNode {
  Clicker(Truth& t, u16 w, u32 l, u64 s, u32 b) : TraderNode(w, 2), truth(t), who(w), life(l), luck(s), begins(b) {}
  Truth& truth;
  const u16 who;
  const u32 life;
  Via out{[this](World& w, NodeId to, std::string_view m) { w.send(to, in_life(life, m)); }};
  u64 luck, last = 0;
  u32 begins;
  i64 program = 0;
  bool over = false;
  void start(World&, std::string_view) override {}
  void wake(World& w) override {
    if (program && !over) TraderNode::wake(out.to(w));
  }
  void on_report(World&, const Report& r) override {
    auto& all = truth.reports[who];
    truth.sim.check(r.number == seen() && r.number <= all.size() && same(r, all[r.number - 1]), "a trader was told something that is not in the final log");
    last = std::max(last, r.request);
  }
  void receive(World& w, NodeId from, std::string_view m) override {
    if (from == kPacer) return go(out.to(w), m);
    if (!program || over || life_in(m) != life) return;
    try {
      TraderNode::receive(out.to(w), from, m.substr(4));
    } catch (const TakenOver&) {
      truth.sim.check(truth.gone.contains(program), "a program was told that it was replaced, and was not");
      over = true, replaced++;
    }
    if (ready()) truth.sim.check(program == truth.program[who] || truth.gone.contains(program), "a program was let in, but its login is not in the final log");
  }
  void go(World& w, std::string_view m) {
    const u32 n = life_in(m);
    if (n < begins || over) return;
    if (!program) return program = w.now(), TraderNode::start(w, "");
    if (!ready() || last >= kOrders) return;
    auto below = [&](u64 k) { return mix(luck, n, k) % k; };
    Command c{};
    u64 roll = below(10);
    c.act = roll < 6 ? Act::Limit : roll < 7 ? Act::Ioc : Act::Cancel;
    c.side = u8(below(2));
    c.price = 1000 + u32(below(20)) - (c.side ? 5 : 15);
    c.qty = 1 + u32(below(50));
    if (c.act == Act::Cancel) c.target = last - below(std::min<u64>(last + 1, 9));
    truth.asked[who][program].push_back(c);  // First, so that a kill in the middle can not hide it.
    truth.asked[who][program].back().id = last + 1;
    c.id = submit(w, c);
    truth.sim.check(c.id == ++last, "a trader counts its commands wrongly");
  }
};

// Could either machine win an election now? Judged from the disks alone.
bool can_go_on(Sim& sim) {
  pair::State at[3];
  for (NodeId i = 0; i < 3; i++)
    pair::each_stored(sim.disk(kExchange + i), [&](u64 what, std::string_view body) {
      if (what == pair::kState) memcpy(&at[i], body.data(), sizeof at[i]);
    });
  for (NodeId i = 0; i < 2; i++)
    for (NodeId voter = 0; voter < 3; voter++) {
      if (voter == i || !sim.node(kExchange + i) || !sim.node(kExchange + voter) || at[i].blank || at[voter].blank) continue;
      const pair::Note &mine = at[i].note, &theirs = at[voter].note;
      if (theirs.allows(i) || (mine.newer_than(theirs) && mine.allows(i))) return true;
    }
  return false;
}
void finish(Sim& sim, Truth& truth, bool lost_one) {
  for (NodeId i = 0; i < 3; i++) lost_one |= !sim.node(kExchange + i);
  if (lost_one && !can_go_on(sim)) return void(stopped++);
  for (NodeId i : {0u, 1u})
    if (auto* m = sim.node<Machine>(kExchange + i)) {
      sim.check(m->venue.applied() == truth.final.size(), "it healed but a machine is still behind");
      if (sim.failure().empty()) truth.compare(m->venue);
    }
  for (NodeId i = 0; i < 4; i++) {
    auto* c = sim.node<Clicker>(kTrade + i);
    sim.check(c->program, "a trader never began");
    const bool newest = c->program == truth.program[c->who];
    sim.check(c->over != newest, "it healed but a program does not know whether it was replaced");
    if (newest) sim.check(c->ready() && !c->waiting() && truth.done[c->who] == kOrders && c->seen() == truth.reports[c->who].size(), "it healed but a trader is still waiting");
  }
  auto* w = sim.node<Watcher>(kWatch);
  sim.check(w->good() && w->session() == truth.session && w->next() == truth.md.size() + 1, "it healed but the follower is still behind");
  if (sim.failure().empty()) w->compare(truth.md.size());
}

std::string words(std::string_view m) {
  if (m.size() > 4 && m.size() % 8 == 4) m.remove_prefix(4);
  Packet h;
  std::string_view body;
  if (read_packet(m, h, body)) {
    constexpr const char* name[]{"changes from ", "heartbeat, next is ", "snapshot up to ", "asks from ", "asks for a snapshot, has "};
    return name[size_t(h.kind)] + std::to_string(h.first) + " in session " + std::to_string(h.session);
  }
  if (m.size() == sizeof(Command)) {
    Command c;
    memcpy(&c, m.data(), sizeof c);
    return (c.act == Act::Login ? "login, has report " : "command ") + std::to_string(c.id);
  }
  Report r;
  if (memcpy(&r, m.data(), std::min(m.size(), sizeof r)); m.size() == sizeof r && r.magic == kReportMagic)
    return r.number ? "report " + std::to_string(r.number) : (r.what == What::Welcome ? "welcome" : "refused, " + std::to_string(int(r.why)));
  pair::Msg p;
  if (m.size() < sizeof p) return "go";
  memcpy(&p, m.data(), sizeof p);
  constexpr const char* name[]{"?", "poll", "would", "ask", "vote", "append", "confirm"};
  return std::string(name[size_t(p.kind) % 7]) + (p.yes ? " yes" : "") + " term " + std::to_string(p.term) + " seq " + std::to_string(p.seq) + " released " + std::to_string(p.released) + " +" + std::to_string(m.size() - sizeof p);
}

Scenario scenario(std::string name, u32 mortal, int blank_in_10 = 0, int stays_dead = 0) {
  Scenario s{std::move(name), kNodes, {}, {}, {}};
  s.plan.active = 4 * kSec;
  s.plan.calm = 4 * kSec;
  s.plan.longest = kSec;
  s.plan.most = 16;
  s.plan.mortal = mortal;
  s.plan.stays_dead = stays_dead;
  s.body = [plan = s.plan, blank_in_10](Sim& sim) {
    sim.describe = words;
    Truth truth(sim);
    u64 disks = 0;
    auto mend = [&](NodeId i, std::string_view stored) -> size_t {
      if (i < 2 && int(mix(sim.seed(), 0xB1A + i, sim.lives(kExchange + i)) % 10) < blank_in_10 && sim.lives(kExchange + i)) return disks++, 0;
      sim.check(!pair::damaged(stored), "a power cut was mistaken for damage");
      return pair::whole(stored);
    };
    sim.add("pacer", [] { return std::make_unique<Pacer>(); });
    for (auto relay : {"line A", "line B", "repair"}) sim.add(relay, [] { return std::make_unique<Relay>(); });
    for (NodeId i : {0u, 1u})
      sim.add("machine " + std::to_string(i), [&, i] {
        pair::Config c;
        if (sim.lives(kExchange + i) && sim.disk(kExchange + i).empty()) c.blank = ++disks;
        return std::make_unique<Machine>(i, c);
      }, [&, i](std::string_view stored) { return mend(i, stored); });
    sim.add("witness", [] { return std::make_unique<Witness>(); }, [&](std::string_view stored) { return mend(2, stored); });
    sim.add("follower", [&] { return std::make_unique<Watcher>(truth); });
    for (NodeId i = 0; i < 4; i++)
      sim.add("trader " + std::to_string(kWho[i]) + "ab"[i == 3], [&, i] { return std::make_unique<Clicker>(truth, kWho[i], u32(sim.lives(kTrade + i)), sim.seed() * 4 + i, i == 3 ? u32(mix(sim.seed(), 0xB) % 300) : 0); });
    while (sim.step(plan.active + plan.calm)) truth.look();
    if (sim.failure().empty()) finish(sim, truth, disks);
  };
  return s;
}
i64 some(u64 seed, u64 which, i64 most) { return i64(mix(seed, 0xA1, which) % u64(most)); }
// Machine 0 leads and is cut off from the other two, but not from the outside. What
// the witness said before that arrives late, so it goes on believing for long. The
// follower hears nobody else. Trader 1 has traded with machine 1 when it comes back
// to machine 0, and trader 3 starts a new program there. Later machine 0 leads again.
std::vector<Fault> old_leader(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), back = t + 330 * kMs + some(seed, 2, 100 * kMs), end = t + kSec, again = end + 300 * kMs, reborn = t + some(seed, 3, 500 * kMs);
  std::vector<Fault> f{{Split, 4, 5, t, end, 0, 1}, {Split, 4, 6, t, end, 0, 1}, {Delay, 6, 4, t - 150 * kMs, t, 450 * kMs, mix(seed, 5)}, {Split, 8, 4, t, back, 0, 1}, {Split, 8, 5, back, end, 0, 1}, {Split, 9, 4, t, end, 0, 1}};
  for (NodeId line : {1u, 2u, 3u}) f.push_back({Cut, 5, line, t, end, 0, 1});
  f.push_back({Kill, 10, 0, reborn, reborn + 100 * kUs, 0, 1, false, 0});
  f.push_back({Kill, 5, 0, again, again + kSec, 0, mix(seed, 4)});
  return f;
}
// Machine 0 dies, perhaps before machine 1 knows what it told the traders. And the
// witness is slow, so for a while machine 1 has won and is not sure of that yet.
std::vector<Fault> winner_not_sure(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec);
  return {{Kill, 4, 0, t, t + kSec, 0, mix(seed, 2)}, {Slow, 6, 0, t, t + kSec, 10 * kMs + some(seed, 3, 50 * kMs), 1}};
}
// Machine 1 is so slow to confirm that a login is sent twice before it is in the
// log. Meanwhile both programs of trader 1 start again.
std::vector<Fault> logins_on_their_way(u64 seed) {
  i64 t = 2 * kSec + some(seed, 1, kSec);
  std::vector<Fault> f{{Freeze, 5, 0, t, t + 190 * kMs, 0, 1, false, 0}};
  for (NodeId trader : {8u, 11u})
    if (i64 at = t + some(seed, trader, 200 * kMs); some(seed, trader + 9, 3)) f.push_back({Kill, trader, 0, at, at + 100 * kUs, 0, 1, false, 0});
  return f;
}
Scenario aimed(std::string name, std::vector<Fault> (*aim)(u64)) {
  Scenario s = scenario(std::move(name), 0);
  s.aim = aim;
  return s;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  Options o(n, a);
  int failed = 0;
  constexpr u32 kMachines = 0b111 << kExchange, kAnybody = 0xffe;
  for (auto& s : {aimed("safe, an old leader goes on talking", old_leader), aimed("safe, a winner that is not sure yet", winner_not_sure),
                  aimed("safe, logins still on their way", logins_on_their_way), scenario("safe", kAnybody), scenario("safe, only the exchange", kMachines), scenario("safe, one machine may never return", kMachines, 0, 300), scenario("safe, any restart may bring a blank disk", kMachines, 3)}) {
    failed += explore(s, o);
    printf("  %llu takeovers, %llu programs replaced, %llu times stopped for good, %llu jumps by snapshot\n  oldest prices called good: %.1f ms\n\n", (unsigned long long)takeovers.exchange(0),
           (unsigned long long)replaced.exchange(0), (unsigned long long)stopped.exchange(0), (unsigned long long)jumps.exchange(0), double(oldest.exchange(0)) / 1e6);
  }
  return failed;
}
