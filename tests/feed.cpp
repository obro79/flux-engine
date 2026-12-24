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
u64 all_kills = 0, all_jumps = 0, all_lost = 0, all_refused = 0;

struct Watcher : FeedNode {
  std::vector<std::pair<u64, Md>> got;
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
    if (moved) got.clear();                  // What came before may be gone from the log.
    expect = n + 1;
  }
  void on_book(World&) override {
    CHECK(good());
    CHECK(!best(0) || !best(1) || best(0) < best(1));
    books++;
  }
};
struct Clicker : TraderNode {
  Random rnd;
  u32 left;
  bool refused = false;
  std::vector<Command> asked;
  std::vector<Report> told;
  Clicker(u16 who, u64 s, u32 n) : TraderNode(who), rnd{s}, left(n) {}
  void on_report(World&, const Report& r) override {
    CHECK(r.number == told.size() + 1);
    told.push_back(r);
  }
  void act(World& w) {
    if (!ready() || !left || refused || waiting() > 20) return;
    left--;
    Command c{};
    u64 roll = rnd.below(10);
    c.act = roll < 5 ? Act::Limit : roll < 6 ? Act::Ioc : roll < 7 ? Act::PostOnly : roll < 9 ? Act::Cancel : Act::Replace;
    c.side = u8(rnd.below(2));
    c.price = 1000 + u32(rnd.below(20)) - (c.side ? 5 : 15);
    c.qty = 1 + u32(rnd.below(50));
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
  int newcomers = 0;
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
          } catch (const std::runtime_error&) {  // The exchange's log no longer has what this trader was told.
            CHECK(lost && clickers.count(m.to));
            clickers[m.to]->left = 0, clickers[m.to]->refused = true;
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
        // Never called good while a known change is missing or the exchange is silent.
        CHECK(!x.good() || (x.next() > x.known[x.session()] && clock - x.heard <= 101'000'000 && clock - x.sent <= 101'000'000));
      }
      for (; newcomers; newcomers--) {
        NodeId id = 40 + NodeId(clickers.size());
        clickers[id] = std::make_unique<Clicker>(u16(id - 39), rnd.next() | 1, 500);
        add(id, clickers[id].get());
      }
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
  // A tiny memory for changes forces some followers to be too far behind.
  p.repair = std::make_unique<RepairNode>(size_t(pick({256, 1 << 16})), kRoom);
  p.add(kRepair, p.repair.get());
  i64 none = 0;
  p.attempt([&] { p.bring_up(); }, none);
  for (NodeId i = 0; i < 4; i++) {
    p.clickers[40 + i] = std::make_unique<Clicker>(u16(1 + i), seed * 100 + i + 1, 1500);
    p.add(40 + i, p.clickers[40 + i].get());
  }
  for (NodeId i = 0; i < 3; i++) {
    p.watchers[20 + i] = std::make_unique<Watcher>();
    p.add(20 + i, p.watchers[20 + i].get());
    if (i == 1 && p.rnd.below(2)) p.dark_until = p.clock + 150'000'000;
    if (i == 1 && p.rnd.below(2)) p.slow_from = p.clock + 50'000'000;
    p.run(p.clock + i64(p.rnd.below(300'000'000)));  // Each joins later than the one before.
  }
  for (int i = 0; i < 1000; i++) {
    p.run(p.clock + 100'000'000);
    if (std::all_of(p.clickers.begin(), p.clickers.end(), [](auto& c) { return !c.second->left; })) p.crash = 0;
    if (p.crash == 0 && p.venue && std::all_of(p.clickers.begin(), p.clickers.end(), [](auto& c) { return c.second->refused || (!c.second->left && !c.second->waiting()); })) break;
  }
  p.lose = p.lose_a = p.lose_b = p.crash = 0;
  p.run(p.clock + 2'500'000'000);  // Longer than a trader's idle check.

  // The truth is what the log says, worked out from nothing.
  Matcher book(kRoom);
  std::vector<Event> events;
  std::vector<Md> truth;
  std::map<u16, std::vector<Command>> took;
  each_command(p.stored, [&](const Command& c) {
    if (c.act == Act::Begin) return;
    took[c.trader].push_back(c);
    events.clear();
    book.apply(c, events);
    add_market_data(events, c.t, truth);
  });
  u64 used = 0, jumps = 0, commands = 0;
  for (auto& [id, w] : p.watchers) {
    CHECK(w->good() && w->next() == truth.size() + 1);
    for (auto& [n, m] : w->got) CHECK(bytes(m) == bytes(truth[n - 1]));
    for (u8 s = 0; s < 2; s++)
      for (u32 price = 900; price < 1100; price++) {
        u64 qty = 0;
        p.venue->book().each_order([&](u8 side, u32 at, u16, u64, u32 open, u32) { qty += side == s && at == price ? open : 0; });
        CHECK(w->qty(s, price) == qty);
      }
    used += w->counts.used, jumps += w->counts.jumps;
    CHECK(w->books > 0);
  }
  for (auto& [id, c] : p.clickers) {
    auto& mine = took[u16(id - 39)];
    if (c->refused) {  // Then it must really have been told something that is gone.
      auto& kept = p.venue->reports(u16(id - 39));
      size_t same = 0;
      while (same < kept.size() && same < c->told.size() && bytes(kept[same]) == bytes(c->told[same])) same++;
      CHECK(same < c->told.size());
      all_refused++;
      continue;
    }
    CHECK(!c->left && !c->waiting() && mine.size() == c->asked.size());  // Every command happened, and once.
    for (size_t i = 0; i < mine.size(); i++) {
      Command a = mine[i], b = c->asked[i];
      a.t = 0, a.trader = 0, a.magic = 0;
      CHECK(bytes(a) == bytes(b));
    }
    auto& all = p.venue->reports(u16(id - 39));
    CHECK(all.size() == c->told.size());
    for (size_t i = 0; i < all.size(); i++) CHECK(bytes(all[i]) == bytes(c->told[i]));
    std::vector<int> answers(mine.size() + 1);
    for (auto& r : c->told) answers[r.request]++;
    for (size_t i = 1; i < answers.size(); i++) CHECK(answers[i] == 1);
    commands += mine.size();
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
// Aimed at one rare order of events. The exchange lost the end of its log and
// gave report 2 a new meaning. The old report 2 arrives late, before the new 3.
// The trader must not go on as if its copy of 2 were the exchange's.
void stale_report() {
  struct Still : World {
    int logins = 0;
    i64 now() override { return 1; }
    void send(NodeId, std::string_view m) override { logins += m.size() == sizeof(Command) && Act(m[offsetof(Command, act)]) == Act::Login; }
    void wake_at(i64) override {}
    void append(std::string_view) override {}
    void flush() override {}
  } w;
  Clicker c(1, 1, 0);
  auto hear = [&](u64 number, i64 session, i64 previous, What what) {
    c.receive(w, kExchange, bytes(Report{number, 0, 0, 0, 0, session, previous, 0, 0, 1, what, Why::None, 0, 0, kReportMagic}));
  };
  c.start(w, "");
  hear(1, 100, 0, What::Accepted);
  hear(0, 200, 0, What::Welcome);
  CHECK(w.logins == 1 && c.told.size() == 1);
  hear(2, 100, 100, What::Traded);  // From the lost part.
  hear(3, 200, 200, What::Traded);  // Its number fits. Its past does not.
  CHECK(w.logins == 2 && c.told.size() == 2);
}
}  // namespace

int main(int argc, char** argv) {
  u64 worlds = argc > 1 ? strtoull(argv[1], nullptr, 10) : 40;
  seed = argc > 2 ? strtoull(argv[2], nullptr, 10) : 1;
  every_bit();
  stale_report();
  for (u64 i = 0; i < worlds; i++, seed++) world(i < 3);
  printf("ok   %llu worlds, %llu kills, %llu jumps by snapshot, %llu commands lost to power cuts, %llu traders told so\n", (unsigned long long)worlds, (unsigned long long)all_kills,
         (unsigned long long)all_jumps, (unsigned long long)all_lost, (unsigned long long)all_refused);
  if (worlds >= 40 && (!all_kills || !all_jumps || !all_lost || !all_refused)) return fprintf(stderr, "some faults never happened\n"), 1;
  return 0;
}
