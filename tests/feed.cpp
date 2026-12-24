// Runs the exchange, its repair service, traders and price followers in a
// pretend world. Messages are lost, repeated, late and out of order, and the
// exchange is killed at any write or send, all from a seed.
//
//   build/feed [WORLDS] [FIRST SEED]
#include <map>
#include <queue>

#include "feed.hpp"
#include "venue.hpp"
using namespace flux;

#define CHECK(x) \
  do { \
    if (!(x)) fprintf(stderr, "%s:%d: %s (seed %llu)\n", __FILE__, __LINE__, #x, (unsigned long long)seed), exit(1); \
  } while (0)

namespace {
u64 seed = 0;
struct Random {
  u64 s;
  u64 next() {
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return s;
  }
  u64 below(u64 n) { return (next() >> 11) % n; }
};
struct Crash {};
constexpr u32 kRoom = 8192;
u64 all_kills = 0, all_jumps = 0, all_lost = 0, all_refused = 0, all_halves = 0, all_taken_over = 0;

struct Watcher : FeedNode {
  std::vector<std::pair<u64, Md>> got;
  std::vector<u64> goods;  // The last change in the book, each time it was called good.
  u64 expect = 0;  // 0 until the first snapshot.
  u64 last = 0;
  int books = 0;
  std::map<i64, u64> known;  // For each session, the newest change any message has told us of.
  i64 heard = 0, sent = 0;
  void on_change(World&, u64 n, const Md& m) override {
    CHECK(expect && n == expect);  // No gap and no repeat.
    expect++;
    got.emplace_back(n, m);
  }
  void on_snapshot(World&, u64 n) override {
    bool moved = std::exchange(last, counts.sessions) != counts.sessions;
    CHECK(!expect || n >= expect || moved);  // Only another session may take us back.
    if (moved) got.clear(), goods.clear();   // What came before may be gone from the log.
    expect = n + 1;
  }
  void on_book(World&) override {
    CHECK(good());
    CHECK(!best(0) || !best(1) || best(0) < best(1));
    books++;
  }
};
struct Clicker : TraderNode {  // One life of a trader's program. It starts knowing nothing.
  u16 who;
  Random rnd;
  u32 left, width;
  bool over = false, refused = false;  // Dead or stopped. Refused: because the exchange lost what it was told.
  i64 program = 0;
  std::vector<Command> asked;
  std::vector<Report> told;
  Clicker(u16 w, u64 s, u32 n, u32 wide) : TraderNode(w), who(w), rnd{s}, left(n), width(wide) {}
  void start(World& w, std::string_view s) override { program = w.now(), TraderNode::start(w, s); }
  void on_report(World&, const Report& r) override {
    CHECK(r.number == told.size() + 1);
    told.push_back(r);
  }
  void act(World& w) {
    if (!ready() || !left || over || waiting() > 20) return;
    left--;
    Command c{};
    u64 roll = rnd.below(40);
    c.act = roll < 20 ? Act::Limit : roll < 23 ? Act::Ioc : roll < 24 ? Act::Market : roll < 28 ? Act::PostOnly : roll < 36 ? Act::Cancel : Act::Replace;
    c.side = u8(rnd.below(2));
    c.price = 1000 + u32(rnd.below(width)) - (c.side ? width / 4 : width * 3 / 4);
    c.qty = c.act == Act::Market ? 5000 : 1 + u32(rnd.below(50));  // Enough to take the whole other side.
    if (!asked.empty()) c.target = asked[asked.size() - 1 - rnd.below(std::min<size_t>(asked.size(), 10))].id;
    c.id = submit(w, c);
    asked.push_back(c);
  }
};

struct Pretend {
  struct Mail {
    i64 at;
    u64 order;
    NodeId to, from;
    std::string text;  // Empty means wake up.
    bool operator<(const Mail& o) const { return std::pair(at, order) > std::pair(o.at, o.order); }
  };
  struct Seat : World {
    Pretend* p;
    NodeId me;
    u64 alarm = 0;  // Only the newest one counts.
    Seat(Pretend* x, NodeId id) : p(x), me(id) {}
    i64 now() override { return p->clock + (me == kExchange || me == kRepair ? p->clock_base : 0); }
    void send(NodeId to, std::string_view m) override { p->post(me, to, m); }
    void wake_at(i64 t) override { p->mail.push({std::max(t - now(), i64(1)) + p->clock, alarm = ++p->order, me, me, ""}); }
    void append(std::string_view r) override { p->store(r); }
    void flush() override { p->flushed = p->stored.size(); }
  };
  Random rnd;
  u64 lose_a, lose_b, lose, repeat, late, crash;  // Chances in 1000. `crash` in 100,000.
  std::map<i64, i64> base_of;  // What it was in each session.
  i64 clock_base = 0;  // How far the exchange machine's clock is from everyone else's.
  i64 clock = 1'000'000, dark_until = 0;  // The first watcher hears nothing until then.
  i64 slow_from = 0;  // For a while, everything reaches the second watcher very late.
  u64 order = 0, crashes = 0;
  std::priority_queue<Mail> mail;
  std::map<NodeId, std::unique_ptr<Seat>> seat;
  std::map<NodeId, Node*> node;
  std::string stored;
  size_t flushed = 0;  // What would survive the loss of the whole machine.
  bool power = false;  // Whether that may happen here.
  u64 lost = 0;
  int newcomers = 0, lives = 0;
  u32 width = 20;       // Of the prices traders use.
  u16 traders = 0;      // Numbers handed out.
  NodeId next_id = 40;  // A new connection has a higher number than any before.
  size_t followed = 0, before = 0;  // `before`: in the log when the repair service started.

  std::unique_ptr<VenueNode> venue;
  std::unique_ptr<RepairNode> repair;
  std::map<NodeId, std::unique_ptr<Watcher>> watchers;
  std::map<NodeId, std::unique_ptr<Clicker>> clickers;

  void add(NodeId id, Node* n, std::string_view s = "") {
    seat[id] = std::make_unique<Seat>(this, id);
    node[id] = n;
    n->start(*seat[id], s);
  }
  void add_trader(u16 who, u32 orders) {
    auto& c = clickers[next_id] = std::make_unique<Clicker>(who, rnd.next() | 1, orders, width);
    add(next_id++, c.get());
  }
  // A trader's program is started again. The old one is dead, or only looked dead.
  void new_life() {
    auto old = std::next(clickers.begin(), long(rnd.below(clickers.size())));
    if (old->second->over || !old->second->left) return;
    u16 who = old->second->who;
    u32 left = old->second->left;
    if (rnd.below(2)) old->second->over = true, node.erase(old->first);
    add_trader(who, left);
  }
  void maybe_crash(NodeId who) {
    if (who == kExchange && rnd.below(100'000) < crash) throw Crash{};
  }
  void store(std::string_view r) {
    maybe_crash(kExchange);  // Before the write,
    stored += r;
    maybe_crash(kExchange);  // and after it.
    if (rnd.below(300) == 0) flushed = stored.size();
  }
  void post(NodeId from, NodeId to, std::string_view m) {
    maybe_crash(from);
    auto one = [&](NodeId src, NodeId dst, u64 chance) {
      if (rnd.below(1000) < chance) return;
      for (int copies = rnd.below(1000) < repeat ? 2 : 1; copies; copies--)
        mail.push({clock + (dst == 21 && clock > slow_from && clock < slow_from + 100'000'000 ? 300'000'000 : 20'000) + i64(rnd.below(rnd.below(1000) < late ? 3'000'000 : 5000)), ++order, dst, src, std::string(m)});
    };
    if (to == kLineA || to == kLineB) {
      for (auto& [id, w] : watchers)
        if (id != 20 || clock > dark_until) one(to, id, to == kLineA ? lose_a : lose_b);
    } else {
      one(from, to, lose);
    }
  }
  void bring_up() {
    venue = std::make_unique<VenueNode>(kRoom);
    add(kExchange, venue.get(), stored);
    base_of[venue->session()] = clock_base;
  }
  void follow() {  // The repair service reads the log a little behind.
    size_t all = stored.size() / sizeof(Command);
    size_t to = followed + rnd.below(all - followed + 1);
    each_command(std::string_view(stored).substr(followed * sizeof(Command), (to - followed) * sizeof(Command)), [&](const Command& c) { repair->follow(c, followed++ < before); });
  }
  void run(i64 until) {
    i64 back = 0;
    while (clock < until && !mail.empty()) {
      Mail m = mail.top();
      mail.pop();
      clock = m.at;
      if (!venue && clock >= back) attempt([&] { bring_up(); }, back);
      follow();
      auto n = node.find(m.to);
      if (n == node.end()) continue;
      Seat& w = *seat[m.to];
      attempt([&] {
        if (!m.text.empty()) try {
            n->second->receive(w, m.from, m.text);
          } catch (const TakenOver&) {
            Clicker& me = *clickers.at(m.to);
            CHECK(std::any_of(clickers.begin(), clickers.end(), [&](auto& c) { return c.second->who == me.who && c.first != m.to; }));
            me.over = true, all_taken_over++;
            node.erase(m.to);
          } catch (const std::runtime_error&) {  // The exchange's log no longer has what this trader was told.
            CHECK(lost && clickers.count(m.to));
            clickers[m.to]->over = clickers[m.to]->refused = true;
            node.erase(m.to);
            newcomers++;  // Someone new takes their place.
          }
        else if (w.alarm == m.order) n->second->wake(w);
      }, back);
      if (auto i = watchers.find(m.to); i != watchers.end()) {
        Watcher& x = *i->second;
        if (!m.text.empty()) {
          Packet h;
          memcpy(&h, m.text.data(), sizeof h);
          u64& known = x.known[h.session];
          known = std::max(known, h.kind == Pack::Snapshot ? h.first : h.first + h.count - 1);
          x.heard = clock;
          if (m.from != kRepair && h.session == x.session()) x.sent = std::max(x.sent, h.sent - base_of[h.session]);
        }
        if (x.good()) x.goods.push_back(x.next() - 1);
        if (!x.got.empty() && x.got.back().first == x.next() - 1 && !x.got.back().second.last) all_halves++;
        // Never called good while a known change is missing or the exchange is silent.
        CHECK(!x.good() || (x.next() > x.known[x.session()] && clock - x.heard <= 101'000'000 && clock - x.sent <= 101'000'000));
      }
      for (; newcomers; newcomers--) add_trader(++traders, 500);
      if (crash && lives < 6 && rnd.below(3000) == 0) lives++, new_life();
      for (auto& [id, c] : clickers)
        if (rnd.below(20) == 0) c->act(*seat[id]);
    }
  }
  template <class F>
  void attempt(F&& f, i64& back) {
    try {
      f();
    } catch (Crash) {
      crashes++;
      if (power && rnd.below(3) == 0) {
        size_t keep = flushed + rnd.below((stored.size() - flushed) / sizeof(Command) + 1) * sizeof(Command);
        lost += (stored.size() - keep) / sizeof(Command);
        stored.resize(keep);
        repair = std::make_unique<RepairNode>(1 << 16, kRoom);
        node[kRepair] = repair.get();
        followed = 0, before = stored.size() / sizeof(Command);
        if (rnd.below(2)) clock_base = -clock + 5'000'000;  // Its clock starts again too, so names go down.
      }
      node.erase(kExchange);
      venue.reset();
      back = clock + i64(rnd.below(30'000'000));
      mail.push({back, ++order, 0, 0, ""});
    }
  }
};

void world(bool print) {
  Pretend p{};
  p.rnd = {seed * 2654435769 + 1};
  auto pick = [&](std::initializer_list<u64> v) { return *(v.begin() + p.rnd.below(v.size())); };
  p.lose_a = pick({0, 10, 200, 1000}), p.lose_b = pick({0, 10, 200}), p.lose = pick({0, 0, 50}), p.repeat = pick({0, 50}), p.late = pick({0, 20, 200});
  p.crash = pick({0, 20, 200});
  p.power = p.rnd.below(2);
  p.width = u32(pick({20, 20, 200}));  // Wide: one order can take so many prices that its changes fill several packets.
  // A tiny memory for changes forces some followers to be too far behind.
  p.repair = std::make_unique<RepairNode>(size_t(pick({256, 1 << 16})), kRoom);
  p.add(kRepair, p.repair.get());
  i64 none = 0;
  p.attempt([&] { p.bring_up(); }, none);
  while (p.traders < 4) p.add_trader(++p.traders, 1500);
  for (NodeId i = 0; i < 3; i++) {
    p.watchers[20 + i] = std::make_unique<Watcher>();
    p.add(20 + i, p.watchers[20 + i].get());
    if (i == 1 && p.rnd.below(2)) p.dark_until = p.clock + 150'000'000;
    if (i == 1 && p.rnd.below(2)) p.slow_from = p.clock + 50'000'000;
    p.run(p.clock + i64(p.rnd.below(300'000'000)));  // Each joins later than the one before.
  }
  for (int i = 0; i < 1000; i++) {
    p.run(p.clock + 100'000'000);
    if (std::all_of(p.clickers.begin(), p.clickers.end(), [](auto& c) { return c.second->over || !c.second->left; })) p.crash = 0;
    if (p.crash == 0 && p.venue && std::all_of(p.clickers.begin(), p.clickers.end(), [](auto& c) { return c.second->over || (!c.second->left && !c.second->waiting()); })) break;
  }
  p.lose = p.lose_a = p.lose_b = p.crash = 0;
  p.run(p.clock + 2'500'000'000);  // Longer than a trader's idle check.

  // The truth is what the log says, worked out from nothing.
  Matcher book(kRoom);
  std::vector<Event> events;
  std::vector<Md> truth;
  std::map<u16, std::vector<Command>> took;
  each_command(p.stored, [&](const Command& c) {
    if (is_session_mark(c)) return;
    took[c.trader].push_back(c);
    CHECK(c.id == took[c.trader].size());
    events.clear();
    book.apply(c, events);
    add_market_data(events, c.t, truth);
  });
  std::array<std::vector<u64>, 2> waiting{std::vector<u64>(kPrices), std::vector<u64>(kPrices)};
  p.venue->book().each_level([&](u8 side, u32 price, u64 qty, u32) { waiting[side][price] = qty; });
  u64 used = 0, jumps = 0, commands = 0;
  for (auto& [id, w] : p.watchers) {
    CHECK(w->good() && w->next() == truth.size() + 1);
    for (auto& [n, m] : w->got) CHECK(bytes(m) == bytes(truth[n - 1]));
    for (u64 n : w->goods) CHECK(n == 0 || truth[n - 1].last);  // Good only at the end of a whole command.
    for (u8 s = 0; s < 2; s++)
      for (u32 price = 1; price < kPrices; price++) CHECK(w->qty(s, price) == waiting[s][price]);
    used += w->counts.used, jumps += w->counts.jumps;
    CHECK(w->books > 0);
  }
  for (auto& [id, c] : p.clickers) {
    auto& all = p.venue->reports(c->who);
    size_t same = 0;
    while (same < all.size() && same < c->told.size() && bytes(all[same]) == bytes(c->told[same])) same++;
    if (c->refused) {  // Then it must really have been told something that is gone.
      CHECK(same < c->told.size());
      all_refused++;
      continue;
    }
    if (c->over && p.lost) continue;  // It died before it could learn of the loss.
    CHECK(same == c->told.size());
    // Whatever it believes was answered is in the log, once, and is its own.
    auto& log = took[c->who];
    for (size_t i = 0; i < c->asked.size(); i++) {
      Command a = c->asked[i];
      bool taken = a.id <= log.size() && log[a.id - 1].program == c->program;
      CHECK(taken || i >= c->asked.size() - c->waiting());
      if (!taken) continue;
      Command b = log[a.id - 1];
      b.t = 0, b.trader = 0, b.magic = 0, b.program = 0;
      CHECK(bytes(a) == bytes(b));
      commands++;
    }
    if (c->over) continue;
    CHECK(!c->left && !c->waiting() && same == all.size());  // And it has heard everything there is.
    std::vector<int> answers(log.size() + 1);
    for (auto& r : c->told) answers[r.request]++;
    for (size_t i = 1; i < answers.size(); i++) CHECK(answers[i] == 1);
  }
  all_kills += p.crashes, all_jumps += jumps, all_lost += p.lost;
  if (print)
    printf("ok   seed %llu: %llu commands, %llu changes used, %llu kills, %llu jumps by snapshot\n", (unsigned long long)seed, (unsigned long long)commands,
           (unsigned long long)used, (unsigned long long)p.crashes, (unsigned long long)jumps);
}
// Change any one bit of a packet and it is thrown away.
void every_bit() {
  Md md[2]{{MdKind::Level, 1, 0, 0, 77, 5, 1, 0, 9}, {MdKind::Trade, 0, 1, 0, 78, 6, 0, 0, 9}};
  std::string text;
  write_packet(text, Pack::Data, {5, 4, 1}, 3, 1, md, 2);
  Packet h;
  std::string_view body;
  CHECK(read_packet(text, h, body));
  for (size_t bit = 0; bit < text.size() * 8; bit++) {
    text[bit / 8] ^= char(1 << bit % 8);
    CHECK(!read_packet(text, h, body));
    text[bit / 8] ^= char(1 << bit % 8);
  }
  for (size_t size = 0; size < text.size(); size++) CHECK(!read_packet({text.data(), size}, h, body));
}

// The rest are aimed at one order of events each. Sends are kept, and the test
// decides what arrives.
struct Hands : World {
  i64 clock;
  std::string log;
  std::vector<std::pair<NodeId, std::string>> out;
  explicit Hands(i64 t) : clock(t) {}
  i64 now() override { return clock; }
  void send(NodeId to, std::string_view m) override { out.emplace_back(to, m); }
  void wake_at(i64) override {}
  void append(std::string_view r) override { log += r; }
  void flush() override {}
};
Command order(u16 who, u64 id, Act act, u8 side = 0, u32 price = 0, u32 qty = 1) { return {0, id, 0, 0, price, qty, who, act, side, kCommandMagic}; }

// The exchange lost the end of its log and gave report 2 a new meaning. The old
// report 2 arrives late, before the new 3. The trader must not go on as if its
// copy of 2 were the exchange's.
void stale_report() {
  Hands w(1);
  Clicker c(1, 1, 0, 20);
  auto hear = [&](u64 number, i64 session, i64 previous, What what) {
    c.receive(w, kExchange, bytes(Report{number, 0, 0, 0, 0, 0, session, previous, 0, 0, 1, what, Why::None, 0, 0, kReportMagic}));
  };
  c.start(w, "");
  hear(1, 100, 0, What::Accepted);
  hear(0, 200, 0, What::Welcome);
  CHECK(w.out.size() == 1 && c.told.size() == 1);
  hear(2, 100, 100, What::Traded);  // From the lost part.
  hear(3, 200, 200, What::Traded);  // Its number fits. Its past does not.
  CHECK(w.out.size() == 2 && c.told.size() == 2);  // It logs in again.
}
// A trader sends the exchange's own mark for a new session.
void forged_mark() {
  Hands w(1000);
  VenueNode venue(kRoom);
  venue.start(w, "");
  venue.receive(w, 16, bytes(order(1, 0, Act::Login)));
  w.clock = 2000, w.log.clear();
  for (int i = 0; i < 3; i++) venue.receive(w, 16, bytes(order(1, 1, Act::Begin)));
  venue.receive(w, 16, bytes(order(0, 0, Act::Login)));
  venue.receive(w, 16, bytes(order(0, 1, Act::Begin)));
  w.out.clear(), venue.wake(w);
  Report r;
  CHECK(venue.session() == 1000);
  CHECK(w.log.size() == sizeof(Command) && w.out[0].second.size() == sizeof r);
  memcpy(&r, w.out[0].second.data(), sizeof r);
  CHECK(venue.reports(1).size() == 1 && r.request == 1 && r.what == What::Rejected && r.why == Why::BadCommand);
}
// One order takes 60 prices, so its changes fill three packets. The book after
// the first never existed at the exchange.
void half_a_command() {
  Hands w(1000), helper(1000), c(1000);
  VenueNode venue(kRoom);
  RepairNode repair(1024, kRoom);
  Watcher feed;
  auto lines = [&](int from, int to) {  // These packets of line A arrive.
    int n = 0;
    for (auto& [at, m] : w.out)
      if (at == kLineA && n++ >= from && n <= to) feed.receive(c, kLineA, m);
  };
  auto ask = [&] {
    for (auto& [to, m] : std::exchange(c.out, {})) repair.receive(helper, 99, m);
    for (auto& [to, m] : std::exchange(helper.out, {})) feed.receive(c, kRepair, m);
  };
  venue.start(w, "");
  venue.receive(w, 16, bytes(order(1, 0, Act::Login)));
  venue.receive(w, 17, bytes(order(2, 0, Act::Login)));
  for (u32 i = 1; i <= 60; i++) venue.receive(w, 16, bytes(order(1, i, Act::Limit, 1, 1000 + i)));
  each_command(w.log, [&](const Command& x) { repair.follow(x); });
  venue.wake(w);
  feed.start(c, ""), lines(0, 9), ask();
  c.clock++, feed.wake(c), ask();
  CHECK(feed.good() && feed.best(1) == 1001);
  int books = feed.books;
  w.out.clear();
  venue.receive(w, 17, bytes(order(2, 1, Act::Market, 0, 0, 60)));
  venue.wake(w);
  lines(0, 1);
  CHECK(!feed.good());
  lines(1, 2);
  CHECK(!feed.good() && feed.books == books);
  lines(2, 3);
  CHECK(feed.good() && feed.books == books + 1 && !feed.best(1));
}
// Two programs with one trader number send the very same order as command 1. Only
// one is taken. The exchange restarts, so the other gets to log in again, and
// hears that command 1 was accepted. It must know that this was not its own.
void two_programs() {
  Hands w(1000), ca(5000), cb(6000);
  Clicker a(1, 1, 0, 20), b(1, 1, 0, 20);
  auto venue = std::make_unique<VenueNode>(kRoom);
  auto talk = [&](Clicker& t, Hands& own, NodeId at) {
    for (int turns = 0; turns < 5; turns++) {
      for (auto& [to, m] : std::exchange(own.out, {})) venue->receive(w, at, m);
      venue->wake(w);
      for (auto& [to, m] : std::exchange(w.out, {}))
        if (to == at) t.receive(own, kExchange, m);
    }
  };
  venue->start(w, "");
  a.start(ca, ""), talk(a, ca, 16);
  b.start(cb, ""), talk(b, cb, 17);
  a.submit(ca, order(1, 0, Act::Limit, 0, 500, 7));
  b.submit(cb, order(1, 0, Act::Limit, 0, 500, 7));
  talk(b, cb, 17);
  CHECK(!b.waiting() && venue->book().resting() == 1);
  venue = std::make_unique<VenueNode>(kRoom);
  venue->start(w, std::string(w.log));
  bool told = false;
  try {
    a.login(ca), talk(a, ca, 18);
  } catch (const TakenOver&) {
    told = true;
  }
  CHECK(told && a.waiting() == 1 && a.told.empty());
}
// A program starts with an empty memory and is told that there are 5 reports. The
// machine dies before they all arrive, and the log keeps 2 commands. If it heard
// nothing of what was lost it can go on. If it did, it is told.
void forgotten(size_t heard) {
  Hands w(1000), c(5000);
  Clicker t(1, 1, 0, 20);
  auto venue = std::make_unique<VenueNode>(kRoom);
  venue->start(w, "");
  venue->receive(w, 16, bytes(order(1, 0, Act::Login)));
  for (u32 i = 1; i <= 5; i++) venue->receive(w, 16, bytes(order(1, i, Act::Limit, 0, 1000)));
  t.start(c, "");
  w.out.clear(), venue->receive(w, 17, c.out[0].second), venue->wake(w);
  for (size_t i = 0; i <= heard; i++) t.receive(c, kExchange, w.out[i].second);  // The first is the welcome.
  CHECK(t.told.size() == heard && !t.ready());
  std::string kept = w.log.substr(0, 3 * sizeof(Command));  // The session mark and two orders.
  w.clock = 9000, venue = std::make_unique<VenueNode>(kRoom), venue->start(w, kept);
  bool told = false;
  try {
    for (NodeId at = 18; at < 22 && !told; at++) {
      w.out.clear(), c.out.clear(), t.wake(c);
      venue->receive(w, at, c.out[0].second), venue->wake(w);
      for (auto& [to, m] : std::exchange(w.out, {}))
        if (to == at) t.receive(c, kExchange, m);
    }
  } catch (const std::runtime_error&) {
    told = true;
  }
  CHECK(told == (heard > 2) && t.ready() == !told);
  if (told) return;
  CHECK(t.submit(c, order(1, 0, Act::Limit, 0, 1000)) == 3);
}
}  // namespace

int main(int argc, char** argv) {
  u64 worlds = argc > 1 ? strtoull(argv[1], nullptr, 10) : 40;
  seed = argc > 2 ? strtoull(argv[2], nullptr, 10) : 1;
  every_bit();
  stale_report();
  forged_mark();
  half_a_command();
  two_programs();
  for (size_t heard = 0; heard < 5; heard++) forgotten(heard);
  for (u64 i = 0; i < worlds; i++, seed++) world(i < 3);
  printf("ok   %llu worlds, %llu kills, %llu jumps by snapshot, %llu commands lost to power cuts, %llu traders told so,\n     %llu packets that ended half way through a command, %llu programs that found another using their number\n",
         (unsigned long long)worlds, (unsigned long long)all_kills, (unsigned long long)all_jumps, (unsigned long long)all_lost, (unsigned long long)all_refused, (unsigned long long)all_halves,
         (unsigned long long)all_taken_over);
  if (worlds >= 40 && (!all_kills || !all_jumps || !all_lost || !all_refused || !all_halves || !all_taken_over)) return fprintf(stderr, "some faults never happened\n"), 1;
  return 0;
}
