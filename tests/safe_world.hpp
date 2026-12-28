// What tests/sim_safe.cpp puts into the pretend world, and what it holds to be true:
// the machines, the traders, the follower, and the truth worked out from the
// released records alone, with a book so simple that it is plainly right.
#pragma once
#include <list>
#include <map>
#include <set>

#include "feed.hpp"
#include "safe.hpp"
#include "sim_forget.hpp"
#include "sim_lines.hpp"
#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;
using pair::Pair;

namespace {
constexpr NodeId kPacer = 0, kWatch = 7, kTrade = 8, kNodes = 12;
constexpr u32 kRoom = 1024, kOrders = 40;
constexpr u16 kWho[]{1, 2, 3, 1};  // Whom each trader program works for.
std::atomic<u64> takeovers{0}, replaced{0}, stopped{0}, jumps{0}, given{0}, forgot{0}, decided{0}, halted{0}, warned{0}, held{0};  // Proof that the hard paths were walked.
std::atomic<i64> oldest{0};

template <class T>
bool same(const T& a, const T& b) { return bytes(a) == bytes(b); }

// Knows only what the traders here send. Oldest order first.
struct Book {
  struct Order {
    u64 id;
    u16 trader, stock;
    u8 side;
    u32 price, open;
  };
  std::list<Order> all;
  std::vector<Event> out;
  std::map<u64, std::pair<u64, u32>> levels() const {  // Each at its spot.
    std::map<u64, std::pair<u64, u32>> m;
    for (auto& o : all) m[Matcher::spot(o.stock, o.side, o.price)].first += o.open, m[Matcher::spot(o.stock, o.side, o.price)].second++;
    return m;
  }
  void level(u16 stock, u8 side, u32 price) {
    auto [qty, n] = levels()[Matcher::spot(stock, side, price)];
    out.push_back({0, 0, qty, price, n, 0, What::LevelSet, Why::None, side, false, stock});
  }
  void apply(const Command& c) {
    out.clear();
    if (c.act == Act::Cancel) {
      auto o = std::find_if(all.begin(), all.end(), [&](auto& x) { return x.trader == c.trader && x.id == c.target; });
      if (o == all.end()) return void(out.push_back({c.target, c.id, c.qty, c.price, 0, c.trader, What::Rejected, Why::UnknownOrder, c.side, false, c.stock}));
      if (o->stock != c.stock) return void(out.push_back({c.target, c.id, c.qty, c.price, 0, c.trader, What::Rejected, Why::OtherStock, c.side, false, o->stock}));
      Order was = *o;
      all.erase(o);
      out.push_back({was.id, c.id, was.open, was.price, 0, was.trader, What::Canceled, Why::Asked, was.side, false, was.stock});
      return level(was.stock, was.side, was.price);
    }
    Order in{c.id, c.trader, c.stock, c.side, c.price, c.qty};
    out.push_back({in.id, c.id, c.qty, in.price, in.open, in.trader, What::Accepted, Why::None, in.side, false, in.stock});
    Why stop = c.act == Act::Limit ? Why::None : Why::NoMoreToTrade;
    for (u32 at = 0;;) {  // `at`: the price being traded at, until it was reported.
      auto best = all.end();
      for (auto o = all.begin(); in.open && o != all.end(); ++o)
        if (o->stock == in.stock && o->side != in.side && (in.side ? o->price >= in.price : o->price <= in.price) && (best == all.end() || (in.side ? o->price > best->price : o->price < best->price))) best = o;
      if (at && (best == all.end() || best->price != at)) level(in.stock, in.side ^ 1, at);
      if (best == all.end()) break;
      if (best->trader == in.trader) {
        if (at == best->price) level(in.stock, in.side ^ 1, at);
        stop = Why::OwnOrder;
        break;
      }
      at = best->price;
      u32 n = std::min(in.open, best->open);
      in.open -= n, best->open -= n;
      out.push_back({best->id, 0, n, at, best->open, best->trader, What::Traded, Why::None, best->side, true, in.stock});
      out.push_back({in.id, 0, n, at, in.open, in.trader, What::Traded, Why::None, in.side, false, in.stock});
      if (!best->open) all.erase(best);
    }
    if (!in.open) return;
    if (stop != Why::None) return void(out.push_back({in.id, 0, in.open, in.price, 0, in.trader, What::Canceled, stop, in.side, false, in.stock}));
    all.push_back(in);
    level(in.stock, in.side, in.price);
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
  bool syncs = true;
  void flush() override {
    if (syncs) real->flush();
  }
  void append_part(std::string_view r) override { real->append_part(r); }
  void keep_parts(size_t n) override {
    if (!syncs) real->flush();  // Only for the pretend world, which wants to see that what is left is safe. Without syncs a kill takes nothing.
    real->keep_parts(n);
  }
  void keep(u64 n, std::string_view all) override { real->keep(n, all); }
  std::string kept(u64 n, size_t from, size_t most) override { return real->kept(n, from, most); }
  void keep_only(const std::vector<u64>& n) override { real->keep_only(n); }
};
// As with TCP, each life of a trader's program has a connection of its own, so a
// late answer to the program before it does not reach it. A message starts with
// the number of that life. The exchange sees connection 16 + 4 * life + trader.
u32 life_in(std::string_view m) {
  u32 n;
  return memcpy(&n, m.data(), sizeof n), n;
}
std::string in_life(u32 life, std::string_view m) { return std::string(bytes(life)).append(m); }

// The two machines and the witness. A program that ends with an error stays down until
// somebody has looked at it. That may happen only after a disk that forgot decided an election.
struct Program : Node {
  explicit Program(const bool& f) : forgot(f) {}
  const bool& forgot;
  bool stopped = false;
  void run(const std::function<void()>& what) {
    if (stopped) return;
    try {
      what();
    } catch (const std::logic_error&) {
      if (!forgot) throw;
      stopped = true, halted++;
    }
  }
};
// The released log of a machine. A kill takes nothing of it, so the next life can find more in
// there than it knows to be released.
struct Released {
  u64 begin = 0;
  std::deque<std::string> all;  // Each command, and what follows it if it came from outside.
  u64 last() const { return begin + all.size(); }
  const std::string& whole(u64 seq) const { return all.at(seq - begin - 1); }
  Command at(u64 seq) const {
    Command c;
    return memcpy(&c, whole(seq).data(), sizeof c), c;
  }
};
// One machine: the thread that takes orders, the one that answers for missing changes, and the
// one that takes snapshots. Those two read the released log a little later.
struct Machine : Program {
  Released& log;
  struct {
    u64 seq = 0, size = 0;
    u32 sum = 0;
  } offered;
  SafeVenue venue;  // It applies 3 commands at a time, so that it is often caught up only in part.
  RepairNode repair{8, kRoom, 9};  // It keeps so few changes that a follower sometimes needs a snapshot, and sends that in small parts.
  u64 read = 0;
  struct {
    VenueNode venue{kRoom};
    RepairNode repair{8, kRoom};
    u64 read = 0, taken = 0;
  } taker;
  const u64 every, luck;  // A snapshot after so many records. 0: never.
  Via out{[](World& w, NodeId to, std::string_view m) { to < 16 ? w.send(to, m) : w.send(kTrade + to % 4, in_life((to - 16) / 4, m)); }};
  Machine(NodeId id, pair::Config c, bool syncs, const bool& f, u64 e, u64 l, Released& r) : Program(f), log(r), venue(id, c, kRoom, 3), every(e), luck(l) { out.syncs = syncs; }
  std::function<void()> released;  // Something may have been, and the machine can die before this event is over.
  bool* refuses = nullptr;  // Set by a start that finds no way to begin. Only a disk that breaks its word may come to that.
  void start(World& w, std::string_view stored) override {
    try {
      venue.start(out.to(w), stored);
    } catch (const Sim::NoRoom&) {
      throw;
    } catch (const std::runtime_error&) {
      if (!refuses) throw;
      *refuses = true;
      throw StartAgain();
    }
    const auto s = venue.take_saved();
    if (s) {
      snapshot::put_into(repair, s->repair), snapshot::put_into(taker.repair, s->repair), snapshot::put_into(taker.venue, s->venue);
      read = taker.read = taker.taken = venue.applied();
    }
    mend_log(s ? s->last : "");
    venue.known_released(log.last());
  }
  // As pair::mend_released_log does. Where R is right it stays as it is, with what is older than the snapshot:
  // a gateway may still read there. Else it begins again behind the snapshot, and has all up to the newest
  // record that the journal has too.
  void mend_log(const std::string& last) {
    const u64 from = venue.applied(), in_journal = venue.pair().last();
    bool right = log.begin <= from && log.last() >= from && log.last() <= in_journal && (log.begin == from || log.whole(from) == last);
    for (u64 n = from + 1; right && n <= log.last(); n++) right = log.whole(n) == record_of(n);
    if (right) return;
    u64 end = std::min(log.last(), in_journal);
    while (end > std::max(from, log.begin) && log.whole(end) != record_of(end)) end--;
    log = {from, {}};
    while (log.last() < end) log.all.push_back(record_of(log.last() + 1));
  }
  // What it says once must stay true, because the repair service and everybody who reads it take it from there.
  bool log_is_right() const {
    const u64 end = venue.pair().last();
    for (u64 n = std::max(log.begin, venue.pair().begin()) + 1; n <= std::min(log.last(), end); n++)
      if (log.whole(n) != record_of(n)) return false;
    return log.last() <= end;
  }
  void wake(World& w) override {
    run([&] { venue.wake(out.to(w)), take_snapshot(w); });
  }
  void receive(World& w, NodeId from, std::string_view m) override {
    try {
      run([&] { hear(w, from, m), take_snapshot(w); });
    } catch (const StartAgain&) {
      given += every != 0;
      throw;
    }
  }
  void take_snapshot(World& w) {
    write_log();
    if (released) released();  // Before a snapshot can cover it. After that its own copy may be gone.
    if (offered.seq && venue.have_snapshot(out.to(w), offered.seq, offered.size, offered.sum)) offered = {};
    const u64 next = taker.taken + every;
    if (!every || offered.seq || log.last() < next + mix(luck, next) % 20) return;
    while (taker.read < next) {
      const Command c = log.at(++taker.read);
      taker.venue.restore(c), taker.repair.follow(c, true);
    }
    const std::string all = snapshot::pack({{1, 0, next, 0}, snapshot::state_of(taker.venue), snapshot::state_of(taker.repair), log.whole(next)});
    out.to(w).keep(taker.taken = next, all);
    offered = {next, all.size(), crc32(all.data(), all.size())};
    if (venue.have_snapshot(out.to(w), offered.seq, offered.size, offered.sum)) offered = {};
  }
  void hear(World& w, NodeId from, std::string_view m) {
    if (from >= kTrade) return venue.receive(out.to(w), 16 + 4 * life_in(m) + from - kTrade, m.substr(4));
    if (from != kRepair) return venue.receive(out.to(w), from, m);
    repair.receive(w, kRepair, m);
    write_log();
    follow_to(venue.applied());
  }
  std::string record_of(u64 seq) const { return venue.pair().entry(seq).data.substr(sizeof(Rec)); }
  void write_log() {
    while (log.last() < venue.applied()) log.all.push_back(record_of(log.last() + 1));
  }
  void follow_to(u64 end) {
    while (read < end) {
      const Command c = log.at(++read);
      repair.follow(c, c.t != venue.mine());
    }
  }
};
struct Witness : Program {  // The pair counts its nodes from 0.
  using Program::Program;
  Pair node{pair::kWitness, {}};
  Via out{[](World& w, NodeId to, std::string_view m) { w.send(to + kExchange, m); }};
  void start(World& w, std::string_view stored) override {
    if (!stopped) node.start(out.to(w), stored);
  }
  void wake(World& w) override {
    if (!stopped) node.wake(out.to(w));
  }
  void receive(World& w, NodeId from, std::string_view m) override {
    run([&] { node.receive(out.to(w), from - kExchange, m); });
  }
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
  explicit Truth(Sim& s) : sim(s), memory(s, kExchange, [&s](NodeId i) -> const Pair* {
    if (i == 2) return s.node(kExchange + 2) ? &s.node<Witness>(kExchange + 2)->node : nullptr;
    return s.node(kExchange + i) ? &s.node<Machine>(kExchange + i)->venue.pair() : nullptr;
  }) {}
  Sim& sim;
  Forgetful memory;    // Once that says `decided`, there is no truth any more, only what the machines still have.
  bool timed = true;   // Clocks can be trusted, so the ages of prices can too.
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
    bool compared = false;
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
    sim.check(s != sent.end() && s->price == c.price && s->qty == c.qty && s->stock == c.stock && s->act == c.act && s->target == c.target, "a command was changed");
    book.apply(c);
    for (auto& e : book.out) {
      if (e.what == What::LevelSet) continue;
      auto& all = reports[e.trader];
      all.push_back({all.size() + 1, c.t, e.order, e.request, e.request ? c.program : 0, e.qty, session, all.empty() ? 0 : all.back().session, e.price, e.open, e.trader, e.stock, e.what, e.why, e.side, e.maker, kReportMagic, {}});
    }
    add_market_data(book.out, c.t, md);
    when.resize(md.size(), sim.time());
  }
  void look() {  // After every event.
    memory.look();
    if (memory.decided) return;
    for (NodeId i : {0u, 1u}) {
      auto* m = sim.node<Machine>(kExchange + i);
      if (!m) continue;
      auto& [life, records, told, compared] = seen[i];
      auto& v = m->venue;
      if (life != sim.lives(kExchange + i)) seen[i] = {sim.lives(kExchange + i), v.pair().begin(), {}, !v.pair().begin()};
      sim.check(records <= final.size(), "a snapshot has records that were not released");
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
      if (began || !compared) compare(v), takeovers += began && sessions > 1;
      if (began || !compared) sim.check(m->log_is_right(), "the released log of a machine has a record that its journal has not");
      compared = true;
    }
  }
  void compare(const SafeVenue& v) {  // Slow, so only now and then.
    auto want = book.levels();
    v.book().each_level_from(0, [&](u16 stock, u8 s, u32 p, u64 qty, u32 n) {
      auto at = want.find(Matcher::spot(stock, s, p));
      sim.check(at != want.end() && at->second == std::pair(qty, n), "a machine's book is wrong");
      if (at != want.end()) want.erase(at);
      return true;
    });
    sim.check(want.empty(), "a machine's book lacks an order");
  }
  i64 last_t = 0;
};

struct Watcher : FeedNode {
  explicit Watcher(Truth& t) : FeedNode(kRoom), truth(t) {}
  Truth& truth;
  u64 expect = 0;
  bool unproven = false;
  i64 newest = 0;  // Session it was in.
  void on_change(World&, u64 n, const Md& m) override {
    if (truth.memory.decided) return;
    truth.sim.check(expect && n == expect, "the follower skipped or repeated a change");
    truth.sim.check(n <= truth.md.size() && same(m, truth.md[n - 1]), "the follower used a change that was not released");
    expect = n + 1;
  }
  void on_snapshot(World&, u64 n) override {
    if (truth.memory.decided) return;
    truth.sim.check(n + 1 >= expect && n <= truth.md.size(), "a snapshot went backwards or past the log");
    if (expect) jumps++;
    expect = n + 1, unproven = true;  // Its parts are from different moments. The books are true once they are good.
  }
  void receive(World& w, NodeId from, std::string_view m) override { FeedNode::receive(w, from, m), check_age(); }
  void wake(World& w) override { FeedNode::wake(w), check_age(); }
  void check_age() {
    if (truth.memory.decided) return;
    // Asked here, because it rarely gets as far as a whole snapshot from an old leader.
    truth.sim.check(session() >= newest, "the follower went back to an older session");
    newest = session();
    if (!good()) return;
    if (std::exchange(unproven, false)) compare(next() - 1);
    if (!truth.timed || next() > truth.md.size()) return;
    i64 age = truth.sim.time() - truth.when[next() - 1];  // Of the first change it does not know.
    for (i64 old = oldest; age > old && !oldest.compare_exchange_weak(old, age);) {}
    truth.sim.check(age < 110 * kMs, "the follower called old prices good");
  }
  void compare(u64 n) { compare_books(truth.sim, *this, truth.md, n); }
};
struct Clicker : TraderNode {
  Clicker(Truth& t, NodeId i, u16 w, u32 l, u64 s, u32 b) : TraderNode(w, 2), truth(t), me(i), who(w), life(l), luck(s), begins(b) {}
  Truth& truth;
  const NodeId me;
  const u16 who;
  const u32 life;
  Via out{[this](World& w, NodeId to, std::string_view m) { w.send(to, in_life(life, m)); }};
  u64 luck, last = 0;
  u32 begins;
  i64 program = 0;
  bool over = false, warned_ = false;
  std::vector<Report> told;
  i64 welcomed = 0;  // The last time a machine let it in.
  void start(World&, std::string_view) override {}
  void wake(World& w) override {
    if (program && !over) TraderNode::wake(out.to(w));
  }
  void on_report(World&, const Report& r) override {
    told.push_back(r);
    if (truth.memory.decided) return void(last = std::max(last, r.request));
    auto& all = truth.reports[who];
    truth.sim.check(r.number == seen() && r.number <= all.size() && same(r, all[r.number - 1]), "a trader was told something that is not in the final log");
    last = std::max(last, r.request);
  }
  void receive(World& w, NodeId from, std::string_view m) override {
    if (from == kPacer) return go(out.to(w), m);
    if (!program || over || life_in(m) != life) return;
    if (Report r; m.size() == 4 + sizeof r && (memcpy(&r, m.data() + 4, sizeof r), r.what == What::Welcome)) welcomed = truth.sim.time();
    try {
      TraderNode::receive(out.to(w), from, m.substr(4));
    } catch (const TakenOver&) {
      truth.sim.check(truth.memory.decided || truth.gone.contains(program), "a program was told that it was replaced, and was not");
      over = true, replaced++;
    } catch (const std::runtime_error&) {  // Told things that the log no longer has.
      if (!truth.memory.decided) throw;
      over = warned_ = true, warned++;
    }
    if (ready() && !truth.memory.decided) truth.sim.check(program == truth.program[who] || truth.gone.contains(program), "a program was let in, but its login is not in the final log");
  }
  void go(World& w, std::string_view m) {
    const u32 n = life_in(m);
    if (n < begins || over) return;
    if (!program) return program = w.now(), TraderNode::start(w, "");
    if (!ready()) return;
    if (last < kOrders) order(w, n);
    for (u32 many = truth.sim.wild(me); many-- && last < 5 * kOrders;) order(w, n + 1000 * (many + 1));  // Gone wild: all at once, on top.
  }
  void order(World& w, u64 n) {
    auto below = [&](u64 k) { return mix(luck, n, k) % k; };
    Command c{};
    u64 roll = below(10);
    c.act = roll < 6 ? Act::Limit : roll < 7 ? Act::Ioc : Act::Cancel;
    c.side = u8(below(2));
    c.price = 1000 + u32(below(20)) - (c.side ? 5 : 15);
    c.qty = 1 + u32(below(50));
    if (c.act == Act::Cancel) c.target = last - below(std::min<u64>(last + 1, 9));
    // Follows from the number of the command, so that a cancel can name the same, mostly.
    c.stock = any_stock(mix(who, below(20) && c.act == Act::Cancel ? c.target : last + 1));
    truth.asked[who][program].push_back(c);  // First, so that a kill in the middle can not hide it.
    truth.asked[who][program].back().id = last + 1;
    c.id = submit(w, c);
    truth.sim.check(c.id == ++last, "a trader counts its commands wrongly");
  }
};

// Could either machine win an election now? Judged from the disks alone.
bool can_go_on(Sim& sim) {
  pair::State at[3];
  auto up = [&](NodeId i) { return sim.node(kExchange + i) && !sim.node<Program>(kExchange + i)->stopped; };
  for (NodeId i = 0; i < 3; i++) {
    const size_t good = pair::each_stored(sim.disk(kExchange + i), [&](u64 what, std::string_view body) {
      if (what == pair::kState || what == pair::kPart) memcpy(&at[i], body.data(), sizeof at[i]);
    });
    if (good == sim.disk(kExchange + i).size() || !up(i)) continue;
    auto& p = i == 2 ? sim.node<Witness>(kExchange + 2)->node : sim.node<Machine>(kExchange + i)->venue.pair();
    at[i].note = p.note(), at[i].blank = p.blank();  // The disk went bad after this program had read it.
  }
  for (NodeId i = 0; i < 2; i++)
    for (NodeId voter = 0; voter < 3; voter++) {
      if (voter == i || !up(i) || !up(voter) || at[i].blank || at[voter].blank) continue;
      const pair::Note &mine = at[i].note, &theirs = at[voter].note;
      if (theirs.allows(i) || (mine.newer_than(theirs) && mine.allows(i))) return true;
    }
  return false;
}
[[maybe_unused]] void finish(Sim& sim, Truth& truth, bool lost_one) {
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
    if (newest) sim.check(c->ready() && !c->waiting() && truth.done[c->who] >= kOrders && truth.done[c->who] == c->last && c->seen() == truth.reports[c->who].size(), "it healed but a trader is still waiting");
  }
  auto* w = sim.node<Watcher>(kWatch);
  sim.check(w->good() && w->session() == truth.session && w->next() == truth.md.size() + 1, "it healed but the follower is still behind");
  if (sim.failure().empty()) w->compare(truth.md.size());
}
// A disk that forgot has decided an election, so some of what was told may be gone. But
// nobody may go on with something that is wrong. Whoever leads now is the measure.
[[maybe_unused]] void nobody_is_deceived(Sim& sim) {
  const Machine* m[2];
  for (NodeId i : {0u, 1u}) m[i] = sim.node<Machine>(kExchange + i);
  auto well = [](const Machine* x) { return x && !x->stopped && !x->venue.pair().blank(); };
  for (auto* x : m) sim.check(!well(x) || x->log_is_right(), "the released log of a machine has a record that its journal has not");
  if (well(m[0]) && well(m[1])) {
    const SafeVenue &a = m[0]->venue, &b = m[1]->venue;
    // What a snapshot has replaced shows in the reports, and in all else once both are equally far.
    for (u16 t = 1; t <= 3; t++)
      for (size_t n = std::min(a.reports(t).size(), b.reports(t).size()); n--;) sim.check(same(a.reports(t)[n], b.reports(t)[n]), "the two machines have told other things, and nobody says so");
    // But for one thing that may differ: the newest time that each gave out. Whoever led may have
    // given one to an order that was dropped, and only has to stay above it.
    auto state = [&](const SafeVenue& v) {
      std::string all = snapshot::state_of(const_cast<VenueNode&>(static_cast<const VenueNode&>(v)));
      const size_t at = sizeof(Session) + sizeof(u64);  // After the session and the number of the next change.
      i64 newest;
      memcpy(&newest, all.data() + at, sizeof newest);
      if (v.applied() > v.pair().begin()) sim.check(newest >= v.command(v.applied()).t, "a machine does not know its newest time");
      return all.erase(at, sizeof newest);
    };
    sim.check(a.applied() != b.applied() || state(a) == state(b), "the two machines are not in the same state, and nobody says so");
    for (u64 n = std::min(a.applied(), b.applied()); n > std::max(a.pair().begin(), b.pair().begin()); n--) sim.check(m[0]->venue.pair().entry(n).data == m[1]->venue.pair().entry(n).data, "the two machines differ, and nobody says so");
  }
  const Machine* leader = well(m[0]) && m[0]->venue.speaks() ? m[0] : well(m[1]) && m[1]->venue.speaks() ? m[1] : nullptr;
  if (!leader) return;  // Nobody is told anything.
  for (NodeId i = 0; i < 4; i++) {
    auto* c = sim.node<Clicker>(kTrade + i);
    if (!c || !c->program || c->over) continue;
    auto& all = leader->venue.reports(c->who);
    bool good = c->told.size() <= all.size();
    for (size_t n = 0; good && n < c->told.size(); n++) good = same(c->told[n], all[n]);
    // If the name of a session is gone too, the machine takes the trader for one who knows more
    // than it does, and sends him to the other one, for ever. So he gets no answer. That he sees.
    const bool let_in = sim.time() - c->welcomed < 3 * kSec;  // He asks every second.
    sim.check(good || !let_in, "a trader was told something else than the log says, and nobody stops him");
    held += !good;
  }
  auto* w = sim.node<Watcher>(kWatch);
  if (!w || !w->good()) return;  // It says that it has no prices.
  sim.check(w->session() == leader->venue.session() && w->next() == leader->venue.changes() + 1, "the follower calls prices good that are gone");
  std::map<u64, std::pair<u64, u32>> at;
  leader->venue.book().each_level_from(0, [&](u16 stock, u8 side, u32 price, u64 qty, u32 orders) { return at[Matcher::spot(stock, side, price)] = {qty, orders}, true; });
  w->each_level([&](u16 stock, u8 side, u32 price, u64 qty, u32 orders) {
    auto x = at.find(Matcher::spot(stock, side, price));
    sim.check(x != at.end() && x->second == std::pair(qty, orders), "the follower's book is wrong, and it does not know");
    if (x != at.end()) at.erase(x);
  });
  sim.check(at.empty(), "the follower's book lacks a price, and it does not know");
}
// While the old leader is still cut off: has everybody found the new one?
[[maybe_unused]] void all_have_moved(Sim& sim, const Truth& truth) {
  for (NodeId i = 0; i < 4; i++)
    if (auto* c = sim.node<Clicker>(kTrade + i); c->program && !c->over)
      sim.check(c->ready() && sim.node<Machine>(c->machine())->venue.session() == truth.session, "a trader is held by a machine that no longer leads");
}
}  // namespace
