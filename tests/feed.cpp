// Runs the exchange, its repair service, traders and price followers in a
// pretend world. Messages are lost, repeated, late and out of order, and the
// exchange is killed at any write or send, all from a seed.
//
//   build/feed [WORLDS] [FIRST SEED]
#include <map>
#include <queue>
#include <set>

#include "feed.hpp"
#include "venue.hpp"
#include "venue_io.hpp"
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
constexpr u16 kLastStock = kStocks - 1;
u64 all_kills = 0, all_jumps = 0, all_lost = 0, all_refused = 0, all_halves = 0, all_taken_over = 0, all_gone_on = 0;

// All prices with orders, as text would be: the same books give the same list.
using Books = std::vector<std::tuple<u16, u8, u32, u64, u32>>;
Books books_of(const Matcher& m) {
  Books all;
  m.each_level_from(0, [&](u16 stock, u8 side, u32 price, u64 qty, u32 orders) { return all.emplace_back(stock, side, price, qty, orders), true; });
  return all;
}
Books books_of(const FeedNode& f) {
  Books all;
  f.each_level([&](u16 stock, u8 side, u32 price, u64 qty, u32 orders) { all.emplace_back(stock, side, price, qty, orders); });
  for (auto [stock, side, price, qty, orders] : all) CHECK(f.qty(stock, side, price) == qty);
  return all;
}

struct Watcher : FeedNode {
  Watcher() : FeedNode(kRoom) {}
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
    const u16 stock = got.empty() ? 1 : got.back().second.stock;
    CHECK(!best(stock, 0) || !best(stock, 1) || best(stock, 0) < best(stock, 1));
    books++;
  }
};
struct Clicker : TraderNode {  // One life of a trader's program. It starts knowing nothing.
  u16 who;
  Random rnd;
  u32 left, width, stocks;
  bool over = false, refused = false;  // Dead or stopped. Refused: because the exchange lost what it was told.
  i64 program = 0;
  std::vector<Command> asked;
  std::vector<Report> told;
  bool may_miss = false;  // Goes on without reports that are gone.
  u64 missed = 0;         // This many. So told begins with the one after.
  Clicker(u16 w, u64 s, u32 n, u32 wide, u32 of = 1) : TraderNode(w), who(w), rnd{s}, left(n), width(wide), stocks(of) {}
  void start(World& w, std::string_view s) override { program = w.now(), TraderNode::start(w, s); }
  void on_report(World&, const Report& r) override {
    CHECK(r.number == missed + told.size() + 1);
    told.push_back(r);
  }
  bool go_on_without(u64 first, u64 last) override {
    CHECK(first == seen() + 1 && last >= first && !ready());
    if (may_miss) told.clear(), missed = last, all_gone_on++;
    return may_miss;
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
    c.stock = u16(kLastStock - rnd.below(stocks));
    if (!asked.empty()) {
      const Command& old = asked[asked.size() - 1 - rnd.below(std::min<size_t>(asked.size(), 10))];
      c.target = old.id;
      if (c.act >= Act::Cancel && rnd.below(20)) c.stock = old.stock;  // Else perhaps the wrong one.
    }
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
  u64 reports = ~u64(0);  // How many of its reports a trader can ask for.
  bool in_line = false;   // What is not a price line is a connection: nothing on it overtakes anything.
  std::map<std::pair<NodeId, NodeId>, i64> newest_at;  // When the last message on each arrives.
  u64 lost = 0;
  int newcomers = 0, lives = 0;
  u32 width = 20;       // Of the prices traders use.
  u32 stocks = 1;       // How many they trade.
  u32 part = kMaxAsk;   // Prices in one part of a snapshot.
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
    auto& c = clickers[next_id] = std::make_unique<Clicker>(who, rnd.next() | 1, orders, width, stocks);
    c->may_miss = true;
    add(next_id++, c.get());
  }
  // A trader's program is started again. The old one is dead, or only looked dead.
  void new_life() {
    auto old = std::next(clickers.begin(), long(rnd.below(clickers.size())));
    if (old->second->over || !old->second->left) return;
    u16 who = old->second->who;
    u32 left = old->second->left;
    const u64 fate = rnd.below(3);
    if (fate == 0) old->second->over = true, node.erase(old->first);
    add_trader(who, left);
    if (fate == 1) reconnect(old->first);
  }
  // It hung for so long that its connection was closed. It comes back on a new
  // one, with a higher number than the program that replaced it.
  void reconnect(NodeId old) {
    NodeId id = next_id++;
    node.erase(old);
    auto c = clickers.extract(old);
    c.key() = id;
    clickers.insert(std::move(c));
    seat[id] = std::make_unique<Seat>(this, id);
    node[id] = clickers[id].get();
    clickers[id]->login(*seat[id]);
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
      for (int copies = rnd.below(1000) < repeat ? 2 : 1; copies; copies--) {
        i64 at = clock + (dst == 21 && clock > slow_from && clock < slow_from + 100'000'000 ? 300'000'000 : 20'000) + i64(rnd.below(rnd.below(1000) < late ? 3'000'000 : 5000));
        if (i64& before_it = newest_at[{src, dst}]; in_line && src != kLineA && src != kLineB) at = before_it = std::max(at, before_it);
        mail.push({at, ++order, dst, src, std::string(m)});
      }
    };
    if (to == kLineA || to == kLineB) {
      for (auto& [id, w] : watchers)
        if (id != 20 || clock > dark_until) one(to, id, to == kLineA ? lose_a : lose_b);
    } else {
      one(from, to, lose);
    }
  }
  void bring_up() {
    venue = std::make_unique<VenueNode>(kRoom, reports);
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
      clock = std::max(m.at, clock + 1);  // Never twice the same: programs are named by the moment they start.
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
          } catch (const std::runtime_error& e) {  // The exchange's log no longer has what this trader was told.
            CHECK(clickers.count(m.to));
            const bool forgot = strstr(e.what(), "no longer keeps");  // Or it was too far behind.
            CHECK(forgot ? reports < 1000 && clickers[m.to]->ready() : lost > 0);
            clickers[m.to]->over = true, clickers[m.to]->refused = !forgot;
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
      for (; newcomers; newcomers--)
        if (traders + 1 < kTraders) add_trader(++traders, 500);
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
        repair = std::make_unique<RepairNode>(1 << 16, kRoom, part);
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
  p.lose_a = pick({0, 10, 200}), p.lose_b = pick({0, 10, 200}), p.lose = pick({0, 0, 50}), p.repeat = pick({0, 50}), p.late = pick({0, 20, 200});
  if (p.rnd.below(4) == 0) (p.rnd.below(2) ? p.lose_a : p.lose_b) = 1000;  // One line is dead, and stays dead.
  p.crash = pick({0, 20, 200});
  p.power = p.rnd.below(2);
  // A message that comes twice or is overtaken would let an old no pass for a new one. A connection never does that.
  if (!p.repeat && p.rnd.below(2)) p.reports = 100, p.in_line = true;
  p.width = u32(pick({20, 20, 200}));  // Wide: one order can take so many prices that its changes fill several packets.
  p.stocks = u32(pick({1, 3, 3, 3000}));
  p.part = u32(pick({7, 50, kMaxAsk}));  // Small: a snapshot is many answers, and people trade meanwhile.
  // A tiny memory for changes forces some followers to be too far behind.
  p.repair = std::make_unique<RepairNode>(size_t(pick({256, 1 << 16})), kRoom, p.part);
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
  auto done = [&] { return std::all_of(p.clickers.begin(), p.clickers.end(), [](auto& c) { return c.second->over || (!c.second->left && !c.second->waiting()); }); };
  for (int i = 0; i < 1000; i++) {
    p.run(p.clock + 100'000'000);
    if (std::all_of(p.clickers.begin(), p.clickers.end(), [](auto& c) { return c.second->over || !c.second->left; })) p.crash = 0;
    if (p.crash == 0 && p.venue && done()) break;
  }
  p.lose = p.crash = 0;
  for (u64* line : {&p.lose_a, &p.lose_b})
    if (*line < 1000) *line = 0;
  // Longer than a trader's idle check. That can be when one learns that he has to stop, and then
  // somebody new comes, who needs time as well. Or answers overtake each other once more.
  auto told = [&] { return std::all_of(p.clickers.begin(), p.clickers.end(), [&](auto& c) { return c.second->over || c.second->seen() == p.venue->reports(c.second->who).size(); }); };
  for (int i = 0; i == 0 || (i < 20 && !(done() && told())); i++) p.run(p.clock + 2'500'000'000);

  // The truth is what the log says, worked out from nothing.
  Matcher book(kRoom);
  std::vector<Event> events;
  std::vector<Md> truth;
  std::map<u16, std::vector<Command>> took;
  std::map<u16, std::vector<i64>> programs;
  each_command(p.stored, [&](const Command& c) {
    if (is_session_mark(c)) return;
    // Once another program has come, nothing from the one before may ever follow.
    auto& names = programs[c.trader];
    if (names.empty() || names.back() != c.program) {
      CHECK(c.act == Act::Login && std::find(names.begin(), names.end(), c.program) == names.end());
      names.push_back(c.program);
    }
    if (!is_order(c)) return;
    took[c.trader].push_back(c);
    CHECK(c.id == took[c.trader].size());
    events.clear();
    book.apply(c, events);
    add_market_data(events, c.t, truth);
  });
  const Books waiting = books_of(p.venue->book());
  CHECK(waiting == books_of(book));
  u64 used = 0, jumps = 0, commands = 0;
  for (auto& [id, w] : p.watchers) {
    CHECK(w->good() && w->next() == truth.size() + 1);
    for (auto& [n, m] : w->got) CHECK(bytes(m) == bytes(truth[n - 1]));
    for (u64 n : w->goods) CHECK(n == 0 || truth[n - 1].last);  // Good only at the end of a whole command.
    CHECK(books_of(*w) == waiting);
    used += w->counts.used, jumps += w->counts.jumps;
    CHECK(w->books > 0);
  }
  VenueNode forgets_nothing(kRoom);
  each_command(p.stored, [&](const Command& c) { forgets_nothing.restore(c); });
  for (auto& [id, c] : p.clickers) {
    const auto& reports = forgets_nothing.reports(c->who);
    const std::vector<Report> all(reports.begin() + long(std::min<u64>(c->missed, reports.size())), reports.end());
    size_t same = 0;
    while (same < all.size() && same < c->told.size() && bytes(all[same]) == bytes(c->told[same])) same++;
    if (c->refused) {  // Then it must really have been told something that is gone. One that had just gone on
      CHECK(same < c->told.size() || (c->missed && p.lost));  // without old reports knew at least how many there had been.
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
    CHECK(c->last() == log.size() && c->open() == p.venue->book().waiting(c->who));  // It knows how many orders it has, whatever it missed.
    if (c->missed) continue;
    std::vector<int> answers(log.size() + 1);
    for (auto& r : c->told) answers[r.request]++;
    for (size_t i = 1; i < answers.size(); i++) CHECK(answers[i] == 1);
  }
  all_kills += p.crashes, all_jumps += jumps, all_lost += p.lost;
  if (print)
    printf("ok   seed %llu: %llu commands, %llu changes used, %llu kills, %llu jumps by snapshot\n", (unsigned long long)seed, (unsigned long long)commands,
           (unsigned long long)used, (unsigned long long)p.crashes, (unsigned long long)jumps);
}
// Change any one bit of a packet and it is thrown away. And nobody waits for more of it than there is.
void every_bit() {
  Md md[2]{{MdKind::Level, 1, 0, 0, 77, 5, 1, 3, 0, 9}, {MdKind::Trade, 0, 1, 0, 78, 6, 0, 3, 0, 9}};
  std::string text;
  write_packet(text, Pack::Data, {5, 4, 1}, 3, 1, md, 2);
  Packet h;
  std::string_view body;
  CHECK(read_packet(text, h, body));
  CHECK(packet_size(text.data(), text.size()) == text.size());
  for (size_t bit = 0; bit < text.size() * 8; bit++) {
    text[bit / 8] ^= char(1 << bit % 8);
    CHECK(!read_packet(text, h, body));
    try {  // In a stream, a wrong bit in the head is refused at once. Behind it, the length is still right.
      CHECK(packet_size(text.data(), text.size()) == text.size() && bit >= 8 * sizeof h);
    } catch (const std::invalid_argument&) {
      CHECK(bit < 8 * sizeof h);
    }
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
Command order(u16 who, u64 id, Act act, u8 side = 0, u32 price = 0, u32 qty = 1, u16 stock = 1) { return {0, id, 0, 0, price, qty, who, act, side, stock, kCommandMagic}; }

// The exchange lost the end of its log and gave report 2 a new meaning. The old
// report 2 arrives late, before the new 3. The trader must not go on as if its
// copy of 2 were the exchange's.
void stale_report() {
  Hands w(1);
  Clicker c(1, 1, 0, 20);
  auto hear = [&](u64 number, i64 session, i64 previous, What what) {
    c.receive(w, kExchange, bytes(Report{number, 0, 0, 0, 0, 0, session, previous, 0, 0, 1, 1, what, Why::None, 0, 0, kReportMagic, {}}));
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
  CHECK(feed.good() && feed.best(1, 1) == 1001);
  int books = feed.books;
  w.out.clear();
  venue.receive(w, 17, bytes(order(2, 1, Act::Market, 0, 0, 60)));
  venue.wake(w);
  lines(0, 1);
  CHECK(!feed.good());
  lines(1, 2);
  CHECK(!feed.good() && feed.books == books);
  lines(2, 3);
  CHECK(feed.good() && feed.books == books + 1 && !feed.best(1, 1));
}
// A program hangs and a new one takes its place. The old one wakes up and comes
// back on a new connection, with the very same order. It must be refused, also
// after the exchange has restarted, and the new one must go on.
void two_programs() {
  Hands w(1000), ca(5000), cb(6000);
  Clicker a(1, 1, 0, 20), b(1, 1, 0, 20);
  auto venue = std::make_unique<VenueNode>(kRoom);
  NodeId last = 16;
  auto talk = [&](Clicker& t, Hands& own) {  // Each time on a new connection. False if it was replaced.
    NodeId at = last++;
    own.out.clear(), t.login(own);
    try {
      for (int turns = 0; turns < 5; turns++) {
        for (auto& [to, m] : std::exchange(own.out, {})) venue->receive(w, at, m);
        venue->wake(w);
        for (auto& [to, m] : std::exchange(w.out, {}))
          if (to == at) t.receive(own, kExchange, m);
      }
    } catch (const TakenOver&) {
      return false;
    }
    return true;
  };
  venue->start(w, "");
  a.start(ca, ""), b.start(cb, "");
  CHECK(talk(a, ca) && talk(b, cb));
  a.submit(ca, order(1, 0, Act::Limit, 0, 500, 7));
  b.submit(cb, order(1, 0, Act::Limit, 0, 500, 7));
  CHECK(!talk(a, ca) && venue->book().resting() == 0);
  CHECK(talk(b, cb) && !b.waiting() && venue->book().resting() == 1);
  Command odd = order(1, 2, Act::Limit, 0, 500);
  odd.program = 77;  // On the right connection, but not the name that logged in there.
  venue->receive(w, last - 1, bytes(odd));
  CHECK(venue->book().resting() == 1);
  w.out.clear();
  const std::string log = w.log;
  venue = std::make_unique<VenueNode>(kRoom), venue->start(w, log);
  CHECK(!talk(a, ca) && a.told.empty() && talk(b, cb));
  // Its last line of defence, should the exchange ever get this wrong: the
  // answer to command 1 names the program that sent it.
  bool told = false;
  try {
    a.receive(ca, kExchange, bytes(venue->reports(1)[0]));
  } catch (const TakenOver&) {
    told = true;
  }
  CHECK(told && a.waiting() == 1);
}
// A clock goes on between two looks at it. A session is named by when it began, and orders
// after it have times of their own. If the name is ahead of the clock, so are they all.
void named_by_the_clock() {
  struct Ticking : Hands {
    using Hands::Hands;
    i64 now() override { return clock += 40; }
  };
  Ticking w(1000);
  VenueNode venue(kRoom);
  venue.start(w, "");
  CHECK(venue.session() <= w.clock);
}
// The log of two machines can be full for a while. Trader 1's order finds no room, and there is
// room again for the next one on the same connection, which is trader 2's. If that were taken,
// it would go ahead. And the login of a new program that finds no room has not happened, so
// the program before it goes on.
void full_for_a_while() {
  struct Small : VenueNode {
    using VenueNode::VenueNode;
    bool room = true;
    bool put_forward(World& w, const Command& c, std::string_view = {}) override { return room && VenueNode::put_forward(w, c); }
  };
  Hands w(1000);
  Small venue(kRoom);
  venue.start(w, "");
  const Command login = order(1, 0, Act::Login), first = order(1, 1, Act::Limit, 0, 500), other = order(2, 1, Act::Limit, 0, 500);
  venue.receive(w, 16, bytes(login)), venue.receive(w, 16, bytes(order(2, 0, Act::Login)));
  CHECK(venue.keeps(16, first) && venue.keeps(16, other));
  venue.room = false, venue.receive(w, 16, bytes(first));
  CHECK(!venue.keeps(16, first));  // So the connection is closed, with all that is still on it.
  venue.room = true, venue.receive(w, 17, bytes(login)), venue.receive(w, 17, bytes(first));
  CHECK(venue.keeps(17, first) && venue.book().resting() == 1);
  Command newer = login;
  newer.program = 77;
  venue.room = false, venue.receive(w, 18, bytes(newer));
  CHECK(!venue.keeps(18, newer));
  venue.room = true, venue.receive(w, 17, bytes(order(1, 2, Act::Limit, 0, 500)));
  CHECK(venue.book().resting() == 2);
}
// Program 2 of a trader logs in, and that is lost together with the lead. Nobody ever hears of
// program 2 again. When this machine leads once more, program 1 goes on: it was never replaced.
void login_lost_with_the_lead() {
  struct Pair : VenueNode {
    using VenueNode::VenueNode;
    bool lost = false;  // On its way into the log, and will never get there.
    bool put_forward(World& w, const Command& c, std::string_view = {}) override { return lost || VenueNode::put_forward(w, c); }
    void leads_again(World& w) { lost = false, forget_connections(), put_forward(w, session_mark(new_name(w))); }
  };
  Hands w(1000);
  Pair venue(kRoom);
  venue.start(w, "");
  const Command login = order(1, 0, Act::Login);
  Command newer = login;
  newer.program = 77;
  venue.receive(w, 16, bytes(login));
  venue.lost = true, venue.receive(w, 17, bytes(newer));
  venue.leads_again(w);
  venue.receive(w, 18, bytes(login)), venue.receive(w, 18, bytes(order(1, 1, Act::Limit, 0, 500)));
  CHECK(venue.book().resting() == 1);
}
// What a follower asks for, and when: the first hole gets 200 us to be filled by
// the other line. So does the next one, however recent the last question was. And
// whoever is very far behind asks for a snapshot.
void asking() {
  Hands w(1'000'000);
  Watcher feed;
  const Session session{5, 0, 1};
  std::string text;
  auto hear = [&](NodeId from, Pack kind, u64 first, u32 count) {
    std::vector<Md> md(count, {MdKind::Trade, 0, 1, 0, 100, 1, 0, 1, 0, 0});
    write_packet(text, kind, session, w.clock, first, md.data(), count);
    feed.receive(w, from, text);
  };
  auto question = [&](i64 later) {  // The first new one within this time, but not one about the time.
    for (i64 end = w.clock + later; w.clock < end;) {
      w.clock += 10'000;
      feed.wake(w);
      for (auto& [to, m] : std::exchange(w.out, {})) {
        Packet h;
        memcpy(&h, m.data(), sizeof h);
        if (h.kind == Pack::AskSnapshot || h.count) return h;
      }
    }
    return Packet{};
  };
  feed.start(w, "");
  hear(kRepair, Pack::Snapshot, 10, 0);
  w.out.clear();
  hear(kLineA, Pack::Data, 13, 2);
  hear(kLineA, Pack::Data, 16, 1);  // 11 and 12 are missing, and 15.
  CHECK(!question(190'000).magic);
  Packet h = question(50'000);
  CHECK(h.kind == Pack::AskRange && h.first == 11 && h.count == 2);
  hear(kRepair, Pack::Data, 11, 2);
  CHECK(!question(190'000).magic);
  h = question(50'000);
  CHECK(h.kind == Pack::AskRange && h.first == 15 && h.count == 1);
  hear(kRepair, Pack::Data, 15, 1);
  hear(kLineA, Pack::Heartbeat, 1'000'000, 0);
  CHECK(question(250'000).kind == Pack::AskSnapshot);
}
// 10,000 stocks, so a snapshot has five parts. Between any two of them people trade. The
// follower hears no line, so it has to ask for that too, and ends with the exchange's
// books. Parts that come twice or late change nothing. `gone`: what happened since the
// first part is no longer kept. Then it needs a second snapshot.
void in_parts(bool gone) {
  Hands w(1000), helper(1000), c(1000);
  VenueNode venue(20'000);
  RepairNode repair(gone ? 64 : 1 << 16, 20'000);
  FeedNode feed(20'000);
  Random rnd{seed * 2654435769 + 1};
  u64 id = 0;
  size_t read = 0;
  auto send = [&](Command x) { x.trader = 1, x.id = ++id, venue.receive(w, 16, bytes(x)); };
  auto trade = [&](u32 orders) {
    for (; orders; orders--) {
      const u16 stock = u16(1 + rnd.below(10'000));
      if (rnd.below(2)) {
        const u8 side = u8(rnd.below(2));
        send(order(1, 0, Act::PostOnly, side, (side ? 2000 : 1000) + u32(rnd.below(3)), 1, stock));
      } else if (const Report& r = venue.reports(1)[rnd.below(id)]; r.what == What::Accepted) {
        Command x = order(1, 0, Act::Cancel, 0, 0, 1, r.stock);
        x.target = r.order, send(x);
      }
    }
    venue.wake(w), w.out.clear();
    each_command(std::string_view(w.log).substr(read), [&](const Command& x) { repair.follow(x); });
    read = w.log.size();
  };
  venue.start(w, ""), venue.receive(w, 16, bytes(order(1, 0, Act::Login)));
  for (u32 i = 0; i < 4 * kMaxAsk + 1000; i++) send(order(1, 0, Act::PostOnly, u8(i % 2), i % 2 ? 2000 : 1000, 1, u16(1 + i / 2)));
  trade(1);
  feed.start(c, "");
  std::vector<std::string> parts;
  int snapshots = 0;
  for (int i = 0; feed.next() <= repair.changes(); i++) {
    CHECK(i < 50 && !feed.good());
    c.out.clear(), helper.out.clear(), helper.clock = c.clock += 1'000'000'000;
    feed.wake(c);
    repair.receive(helper, 99, c.out.back().second);
    Packet h;
    const std::string answer = helper.out.at(0).second;
    memcpy(&h, answer.data(), sizeof h);
    CHECK(h.count <= kMaxAsk);
    if (h.kind == Pack::Snapshot) {
      if (!h.spot) snapshots++, parts.clear();
      parts.push_back(answer);
      if (snapshots == 1) trade(100);
    }
    feed.receive(c, kRepair, answer), feed.receive(c, kRepair, answer);
    if (!parts.empty()) feed.receive(c, kRepair, parts[rnd.below(parts.size())]);
  }
  CHECK(snapshots == 1 + gone && parts.size() == 5 && venue.book().levels() > 4 * kMaxAsk);
  CHECK(books_of(feed) == books_of(venue.book()));
  std::string beat;
  write_packet(beat, Pack::Heartbeat, {1000, 0, 1}, helper.clock, repair.changes() + 1, nullptr, 0);
  feed.receive(c, kLineA, beat);
  CHECK(feed.good());
}
// The second part of a snapshot has change 12 in it. Before the follower has heard of 11 and 12
// themselves, the exchange loses its power and with it those two. The books are at 10 by number,
// and still hold what never happened. So they may not be kept.
void parts_that_never_happened() {
  Hands c(1000);
  FeedNode feed(kRoom);
  const auto hear = [&](NodeId from, Pack kind, Session s, u64 first, std::vector<Md> md, u64 spot = 0) {
    std::string m;
    write_packet(m, kind, s, 1000, first, md.data(), u32(md.size()), 1000, spot);
    feed.receive(c, from, m);
  };
  const Md one{MdKind::Level, 0, 0, 0, 500, 1, 1, 1, 0, 1}, two{MdKind::Level, 0, 1, 0, 500, 1, 1, 2, 0, 1};
  const Session before{1000, 0, 1};
  feed.start(c, "");
  hear(kRepair, Pack::Snapshot, before, 10, {one});
  hear(kRepair, Pack::Snapshot, before, 12, {two}, Matcher::spot(1, 0, 500) + 1);
  CHECK(feed.next() == 11 && feed.best(2, 0) == 500 && !feed.good());
  c.out.clear();
  hear(kLineA, Pack::Heartbeat, {2000, 1000, 11}, 11, {});
  Packet h;
  CHECK(!feed.good() && !c.out.empty());
  memcpy(&h, c.out.back().second.data(), sizeof h);
  CHECK(h.kind == Pack::AskSnapshot && h.spot == 0);
}
// A part of a snapshot: these prices for one share each, and whether there are more.
std::string part_of(u64 number, const Session& session, i64 now, std::vector<std::pair<u16, u32>> prices, bool more, u64 spot = 0, i64 asked = 0) {
  std::vector<Md> md;
  for (auto [stock, price] : prices) md.push_back({MdKind::Level, 0, 0, 0, price, 1, 1, stock, 0, 0});
  if (!md.empty() && !more) md.back().last = 1;
  std::string text;
  write_packet(text, Pack::Snapshot, session, now, number, md.data(), u32(md.size()), asked, spot);
  return text;
}
// The last question, if it is one for changes or a snapshot.
Packet question(Hands& w, FeedNode& feed, i64 later) {
  w.out.clear(), w.clock += later, feed.wake(w);
  Packet h{};
  for (auto& [to, m] : w.out)
    if (Packet x; memcpy(&x, m.data(), sizeof x), x.kind == Pack::AskSnapshot || x.count) h = x;
  return h;
}
// The very last stock and price, and what comes back from a late part or one far ahead.
void odd_parts() {
  Hands w(1'000'000'000);
  FeedNode feed(kRoom);
  const Session session{5, 0, 1};
  auto part = [&](u64 number, std::vector<std::pair<u16, u32>> prices, bool more, u64 spot) { feed.receive(w, kRepair, part_of(number, session, w.clock, std::move(prices), more, spot)); };
  feed.start(w, "");
  part(50, {{1, 100}}, true, 0);
  const u64 next = Matcher::spot(1, 0, 100) + 1;
  Packet h = question(w, feed, 60'000'000);
  CHECK(h.kind == Pack::AskSnapshot && h.spot == next);
  part(49, {{2, 200}}, false, next);  // Older than the first one. It lacks change 50, and nobody would ask for that.
  CHECK(!feed.next() && !feed.qty(2, 0, 200));
  part(1'000'000, {{kLastStock, kPrices - 1}}, false, next);
  CHECK(feed.next() == 51 && !feed.good() && feed.levels() == 2 && feed.best(kLastStock, 0) == kPrices - 1);
  h = question(w, feed, 1'000'000);
  CHECK(h.kind == Pack::AskRange && h.first == 51);  // Far behind, but another snapshot would end no better.
}
// A follower takes a snapshot in three parts, and between two of them somebody buys. Then
// the machine loses power. If its log kept that order the follower goes on with what it
// has. If not, the third part holds an order that never was, and it has to start again.
void lost_in_parts(bool lose) {
  Hands w(1'000'000'000), helper(1);
  RepairNode one(1024, 64, 1), two(1024, 64, 1);  // One price in each part.
  FeedNode feed(64);
  int snapshots = 0;
  auto ask = [&](RepairNode& of) {
    const Packet h = question(w, feed, 60'000'000);
    snapshots += h.kind == Pack::AskSnapshot && !h.spot;
    helper.clock = w.clock, helper.out.clear();
    for (auto& [to, m] : std::exchange(w.out, {})) of.receive(helper, 99, m);
    for (auto& [to, m] : helper.out) feed.receive(w, kRepair, m);
  };
  auto beat = [&](const Session& s, u64 next) {
    std::string text;
    write_packet(text, Pack::Heartbeat, s, w.clock, next, nullptr, 0);
    feed.receive(w, kLineA, text);
  };
  auto buys = [&](u16 stock) { return order(1, stock, Act::Limit, 0, 100u * stock, 5, stock); };
  one.follow(session_mark(5)), one.follow(buys(1)), one.follow(buys(2));
  feed.start(w, ""), ask(one);
  one.follow(buys(3)), ask(one), ask(one);
  CHECK(feed.next() == 3 && feed.best(3, 0) == 300 && snapshots == 1);
  two.follow(session_mark(5), true), two.follow(buys(1), true), two.follow(buys(2), true);
  if (!lose) two.follow(buys(3), true);
  two.follow(session_mark(100));
  for (int i = 0; i < 8; i++) beat({100, 5, two.changes() + 1}, two.changes() + 1), ask(two);
  CHECK(feed.good() && feed.next() == two.changes() + 1 && feed.best(2, 0) == 200 && feed.best(3, 0) == (lose ? 0 : 300) && snapshots == 1 + lose);
}
// One trader fills the book, and moves his lowest orders to the top after each part. So
// they are in the next part again. The follower has room for twice what the exchange has.
// If that is not enough it begins again, as often as it must, and never stops.
void ahead_of_the_parts(u32 moves, bool fits) {
  constexpr u32 kFew = 100;
  Hands w(1'000'000'000), helper(1);
  Matcher truth(kFew);
  RepairNode repair(1 << 16, kFew, 10);
  FeedNode feed(kFew);
  std::vector<Event> events;
  std::deque<u64> mine;
  u64 id = 0;
  auto go = [&](Act act, u64 target) {
    id++;
    Command c = order(1, id, act, 1, 1000 + u32(id));
    c.target = target;
    repair.follow(c), events.clear(), truth.apply(c, events), mine.push_back(id);
  };
  repair.follow(session_mark(1));
  while (id < kFew) go(Act::Limit, 0);
  feed.start(w, "");
  int snapshots = 0, whole = 0;
  size_t most = 0;
  std::map<u64, Books> then{{repair.changes(), books_of(truth)}};  // After each command.
  for (int parts = 0; feed.next() <= repair.changes(); parts++) {
    CHECK(parts < 200);
    const Packet h = question(w, feed, 1'000'000'000);  // After a second it asks for the time as well, and hears what is new.
    snapshots += h.kind == Pack::AskSnapshot && !h.spot;
    helper.clock = w.clock, helper.out.clear(), repair.receive(helper, 99, w.out.back().second);
    feed.receive(w, kRepair, helper.out.at(0).second);
    most = std::max(most, feed.levels());
    // The judge of a day is told of the whole book when it says so, and compares it with the log.
    if (auto at = then.find(feed.next() - 1); feed.of_one_moment() && at != then.end()) {
      CHECK(books_of(feed) == at->second);
      whole++;
    }
    for (u32 i = 0; i < moves && parts < 100; i++) go(Act::Replace, mine.front()), mine.pop_front(), then[repair.changes()] = books_of(truth);
  }
  CHECK(books_of(feed) == books_of(truth) && most > kFew && most <= 2 * kFew && (snapshots == 1) == fits && whole);
}
// Everything from before there were stocks is refused, and at once: a log, a snapshot, a
// client that trades and one that asks for prices.
void version_1() {
  Command old = order(1, 1, Act::Limit);
  old.stock = 0x4d43, old.magic = 0x3144;  // Where these are now was one number, 0x31444d43.
  Rec r{};
  r.kind = Frame, r.len = sizeof old;
  auto refuses = [&](auto&& f) {
    try {
      f();
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
    return std::string("nothing");
  };
  CHECK(refuses([&] { command_in(r, reinterpret_cast<const char*>(&old)); }).find("before there were stocks") != std::string::npos);
  CHECK(refuses([&] { command_size(reinterpret_cast<const char*>(&old), sizeof old); }) == "not a command");
  const u32 packet = 0x31544b50;  // Its question had 64 bytes. The first four are enough.
  CHECK(refuses([&] { ask_size(reinterpret_cast<const char*>(&packet), 4); }) == "not a request");
  std::string question;
  write_packet(question, Pack::AskSnapshot, {1, 0, 0}, 5, 1, nullptr, 0);
  for (size_t n = 0; n < question.size(); n++) CHECK(ask_size(question.data(), n) == 0);
  CHECK(ask_size(question.data(), question.size()) == sizeof(Packet));
  // One node down, the same message changes nothing.
  Hands w(1000);
  VenueNode venue(kRoom);
  venue.start(w, ""), venue.receive(w, 16, bytes(order(1, 0, Act::Login)));
  w.log.clear(), venue.receive(w, 16, bytes(old));
  CHECK(w.log.empty() && venue.reports(1).size() == 0);
}
// A clock moves on between two looks at it. A session is still named by the time it began, and
// not by one that is yet to come. Only a clock that went back is a reason for that.
void a_name_is_a_time() {
  struct Moving : Hands {
    using Hands::Hands;
    i64 now() override { return clock += 1000; }
  } w(5'000'000'000);
  for (i64 before = 0; w.clock < 5'000'100'000;) {
    const i64 from = w.clock;
    VenueNode venue(kRoom);
    venue.start(w, std::string(w.log));
    CHECK(venue.session() > from && venue.session() > before && venue.session() <= w.clock);
    before = venue.session();
  }
  w.clock = 1'000'000'000;  // Then it is later than all that is in the log, and most likely a name never used.
  const std::string log = w.log;
  std::set<i64> names;
  for (int i = 0; i < 100; i++) {
    VenueNode venue(kRoom);
    venue.start(w, log);
    CHECK(venue.session() > 5'000'000'000 && names.insert(venue.session()).second);
  }
}
// A trader with a long history logs in. It gets a slice at a time, so that an
// answer to somebody else does not have to wait behind all of it.
void far_behind() {
  Hands w(1000);
  VenueNode venue(kRoom);
  venue.start(w, "");
  venue.receive(w, 16, bytes(order(1, 0, Act::Login)));
  venue.receive(w, 17, bytes(order(2, 0, Act::Login)));
  for (u32 i = 1; i <= 5000; i++) venue.receive(w, 16, bytes(order(1, i, Act::Cancel)));
  venue.receive(w, 18, bytes(order(1, 0, Act::Login)));
  venue.receive(w, 17, bytes(order(2, 1, Act::Cancel)));
  w.out.clear(), venue.wake(w);
  CHECK(w.out.size() < 500 && std::any_of(w.out.begin(), w.out.end(), [](auto& m) { return m.first == 17; }));
  for (int i = 0; i < 30; i++) venue.wake(w);
  CHECK(std::count_if(w.out.begin(), w.out.end(), [](auto& m) { return m.first == 18; }) == 5000);
}
// The exchange keeps the newest 1000 reports of a trader who has 1500. Whoever has
// 500 or more hears the rest. Whoever has fewer is refused, and learns how to go on
// without what is gone. A report that is gone is never just skipped.
void too_old() {
  Hands w(1000), c(5000);
  VenueNode venue(kRoom, 1000);
  venue.start(w, "");
  auto say = [&](NodeId at, const Command& x) {
    w.out.clear(), venue.receive(w, at, bytes(x));
    for (int i = 0; i < 10; i++) venue.wake(w);
    std::vector<Report> heard;
    for (auto& [to, m] : w.out)
      if (Report r; to == at) memcpy(&r, m.data(), sizeof r), heard.push_back(r);
    return heard;
  };
  say(16, order(1, 0, Act::Login));
  for (u32 i = 1; i <= 1500; i++) CHECK(say(16, order(1, i, i < 3 ? Act::Limit : Act::Cancel, 0, 1000)).back().number == i);
  auto login = [&](u64 has, i64 session) {
    Command x = order(1, has, Act::Login);
    x.target = u64(session);
    return say(17, x);
  };
  auto heard = login(500, 1000);
  CHECK(heard.size() == 1001 && heard[0].what == What::Welcome && heard[1].number == 501 && heard.back().number == 1500);
  CHECK(login(500, 999)[0].why == Why::UnknownReport && login(1501, 1000)[0].why == Why::UnknownReport);
  for (u64 has : {u64(0), u64(499)}) {
    heard = login(has, has ? 1000 : 0);
    CHECK(heard.size() == 1 && heard[0].what == What::Refused && heard[0].why == Why::UnknownReport);
    CHECK(heard[0].order == 1500 && heard[0].request == 1500 && heard[0].qty == 500 && heard[0].previous == 1000);
  }
  CHECK(login(heard[0].qty, heard[0].previous).size() == 1001);
  // The trader of feed.hpp starts with nothing and needs all of it. It must stop and say
  // the true reason, unless its program chose to go on. Nobody told that program of its
  // first two orders, but it learns that they are open and which numbers they may have.
  auto start = [&](TraderNode& t) {
    t.start(c, "");
    for (int i = 0; i < 3; i++) {
      w.out.clear(), venue.receive(w, 18, std::exchange(c.out, {}).back().second);
      for (int k = 0; k < 10; k++) venue.wake(w);
      for (auto& [to, m] : std::exchange(w.out, {}))
        if (to == 18) t.receive(c, kExchange, m);
      if (t.ready()) return;
    }
  };
  TraderNode stops(1);  // It was not asked, so it never goes on.
  Clicker goes_on(1, 1, 0, 20);
  std::string why;
  try {
    start(stops);
  } catch (const std::runtime_error& e) {
    why = e.what();
  }
  CHECK(why == "the exchange no longer keeps reports 1 to 500 of this trader" && !stops.ready());
  goes_on.may_miss = true, c.clock++, c.out.clear();
  start(goes_on);
  CHECK(goes_on.ready() && goes_on.missed == 500 && goes_on.told.size() == 1000 && goes_on.open() == 2 && goes_on.last() == 1500);
  // Nor does it know their stocks. A cancel for the wrong one does nothing, and is told the right one.
  CHECK(venue.book().waiting(1) == 2);
  auto cancel = [&](u64 target, u16 stock = 1) {
    Command x = order(1, 0, Act::Cancel, 0, 0, 1, stock);
    x.target = target;
    goes_on.submit(c, x), venue.receive(w, 18, c.out.back().second), venue.wake(w);
    for (auto& [to, m] : std::exchange(w.out, {}))
      if (to == 18) goes_on.receive(c, kExchange, m);
    return goes_on.told.back().what == What::Canceled;
  };
  CHECK(!cancel(2, 5) && goes_on.told.back().why == Why::OtherStock && goes_on.told.back().stock == 1 && goes_on.told.back().order == 2);
  CHECK(!cancel(3) && goes_on.open() == 2 && cancel(2) && goes_on.open() == 1 && cancel(1) && goes_on.open() == 0 && !goes_on.waiting());
  // It was told no twice, because it had asked twice. The second no is old news.
  Clicker twice(1, 1, 0, 20);
  twice.may_miss = true, c.clock++, c.out.clear(), twice.start(c, "");
  w.out.clear(), venue.receive(w, 19, c.out[0].second), venue.receive(w, 19, c.out[0].second);
  for (auto& [to, m] : std::exchange(w.out, {})) twice.receive(c, kExchange, m);
  CHECK(twice.missed == 504 && c.out.size() == 2);
}
// A slow exchange is flooded and has more to say than fits in one packet. Whoever has only the
// first one lacks a change that is old by then. It must not call its prices good.
void first_of_two() {
  Hands w(1'000'000'000), helper(1);
  VenueNode venue(kRoom);
  RepairNode repair;
  FeedNode feed(kRoom);
  auto put = [&](const Command& c) { w.log.clear(), venue.receive(w, 16, bytes(c)); each_command(w.log, [&](const Command& x) { repair.follow(x); }); };
  venue.start(w, "");
  each_command(w.log, [&](const Command& c) { repair.follow(c); });
  put(order(1, 0, Act::Login));
  w.out.clear(), feed.start(w, "");
  while (!w.out.empty()) {
    helper.clock = w.clock, helper.out.clear(), repair.receive(helper, 99, w.out.back().second);
    w.out.clear(), feed.receive(w, kRepair, helper.out.at(0).second);
    if (feed.next()) break;
  }
  auto tell = [&] {
    w.out.clear(), venue.wake(w);
    std::vector<std::string> said;
    for (auto& [to, m] : w.out)
      if (to == kLineA) said.push_back(m);
    return said;
  };
  w.clock += 1'000'000'000, feed.wake(w);  // It asks for the time.
  helper.clock = w.clock, helper.out.clear(), repair.receive(helper, 99, w.out.back().second), feed.receive(w, kRepair, helper.out.at(0).second);
  for (auto& m : tell()) feed.receive(w, kLineA, m);
  CHECK(feed.good());
  for (u64 id = 1; id <= kMdPerPacket + 10; id++) w.clock += 5'000'000, put(order(1, id, Act::Limit, 0, 1000 + u32(id)));
  const auto two = tell();
  CHECK(two.size() == 3);  // And the heartbeat.
  feed.receive(w, kLineA, two[0]);
  CHECK(feed.next() == kMdPerPacket + 1 && feed.good());  // The next change is 50 ms old, so far.
  w.clock += 60'000'000, feed.wake(w);
  CHECK(!feed.good());
  feed.receive(w, kLineA, two[1]);
  CHECK(feed.next() == kMdPerPacket + 11 && feed.good());
}
// Reports are made faster than they are sent. One who is more than half of what is
// kept behind gets more than a slice. One whose next report is gone is refused.
void too_slow() {
  Hands w(1000);
  VenueNode venue(kRoom, 1000);
  venue.start(w, "");
  venue.receive(w, 16, bytes(order(1, 0, Act::Login))), w.out.clear();
  u32 id = 0;
  auto more = [&](u32 n) {
    while (n--) venue.receive(w, 16, bytes(order(1, ++id, Act::Cancel)));
    venue.wake(w);
    std::vector<Report> heard;
    for (auto& [to, m] : w.out)
      if (Report r; to == 16) memcpy(&r, m.data(), sizeof r), heard.push_back(r);
    w.out.clear();
    return heard;
  };
  auto back = [&](u64 has) {
    Command x = order(1, has, Act::Login);
    x.target = 1000;
    venue.receive(w, 16, bytes(x));
  };
  // Whoever makes many reports gets them as fast as it makes them.
  CHECK(more(400).size() == 400 && more(600).size() == 600);
  // Whoever comes back for old ones gets a slice each time, however far behind it is.
  back(0);
  auto heard = more(0);
  CHECK(heard.size() == 257 && heard[0].what == What::Welcome && heard.back().number == 256);
  CHECK(more(256).back().number == 768);  // The very last moment: report 257 is the oldest there is.
  back(256);
  heard = more(1);
  CHECK(heard.size() == 2 && heard[1].what == What::Refused && heard[1].why == Why::UnknownReport && heard[1].qty == 257);
  venue.receive(w, 16, bytes(order(1, ++id, Act::Cancel)));
  CHECK(venue.reports(1).size() == 1257);  // Not logged in any more.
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

// Real sockets from here on. Messages are 8 bytes long, unless a test says so.
struct Caller {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  explicit Caller(int port) {
    auto at = local(port);
    int size = 8 << 10;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    CHECK(!connect(fd, reinterpret_cast<sockaddr*>(&at), sizeof at));
  }
  Caller(const Caller&) = delete;
  ~Caller() { close(fd); }
  void say(size_t messages) {
    std::string text(8 * messages, 'x');
    CHECK(::send(fd, text.data(), text.size(), 0) == ssize_t(text.size()));
  }
};
size_t eight(const char*, size_t have) { return have >= 8 ? 8 : 0; }
int free_port() {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  auto at = local(0);
  socklen_t n = sizeof at;
  CHECK(!bind(fd, reinterpret_cast<sockaddr*>(&at), sizeof at) && !getsockname(fd, reinterpret_cast<sockaddr*>(&at), &n));
  close(fd);
  return ntohs(at.sin_port);
}
void busy_wait(i64 ns) {
  for (i64 end = now_ns() + ns; now_ns() < end;) {}
}

// Many talkers with a lot to say. Each gets as many turns as any other, and
// messages left over from a turn do not wait for something new to arrive.
void turns() {
  const int port = free_port();
  Door door(port, eight, false);
  std::vector<std::unique_ptr<Caller>> callers;
  for (int i = 0; i < 20; i++) callers.push_back(std::make_unique<Caller>(port)), door.serve(1000, [](NodeId, std::string_view) {});
  for (auto& c : callers) c->say(20);
  usleep(300'000);  // On a busy machine the bytes take a while, and who has said nothing yet gets no turn.
  std::map<NodeId, int> heard;
  int all = 0;
  while (all < 400) {
    const i64 t = now_ns();
    const int before = all;
    door.serve(5000, [&](NodeId id, std::string_view) { heard[id]++, all++, busy_wait(30'000); });
    CHECK(now_ns() - t < 4'000'000'000 && all > before);
    auto [least, most] = std::minmax_element(heard.begin(), heard.end(), [](auto& a, auto& b) { return a.second < b.second; });
    if (heard.size() < 20) CHECK(most->second == 1);  // Nobody has a second turn before everyone had a first.
    else CHECK(most->second - least->second <= 1);
    CHECK(all - before <= 20);
  }
}
// Traders come all at once after a takeover, and hang up if they are not let in soon.
// So one round lets in everybody who waits, up to the most there can be.
void all_at_once() {
  need_files(1200);
  const int port = free_port();
  Door door(port, eight, false);
  std::vector<std::unique_ptr<Caller>> callers;
  size_t heard = 0;
  int rounds = 0;
  while (callers.size() < 500) {
    for (int i = 0; i < 50; i++) callers.push_back(std::make_unique<Caller>(port)), callers.back()->say(1);  // No more than can wait outside.
    for (; heard < callers.size(); rounds++) door.serve(5000, [&](NodeId, std::string_view) { heard++; });
  }
  CHECK(rounds < 200);
}
// One client leaves far too much unread. Its next questions have to wait. A door
// for orders goes on taking them from everyone else. A door for large answers waits until it has cut that
// client off, which must not take long, and somebody who only waits for their
// turn meanwhile is not cut off with it.
void hoarder(bool waits) {
  const int port = free_port();
  Door door(port, eight, waits);
  Caller rude(port);
  door.serve(1000, [](NodeId, std::string_view) {});
  Caller polite(port);
  door.serve(1000, [](NodeId, std::string_view) {});
  rude.say(10);
  const std::string large(80 << 20, 'x');
  const i64 t = now_ns();
  door.serve(1000, [&](NodeId id, std::string_view) { door.send(id, large); });
  polite.say(1);
  int heard = 0;
  // So long, and not so many rounds: there is always room to send the rude one more, so a round takes no time.
  for (const i64 said = now_ns(); !heard && now_ns() - said < (waits ? 10'000'000 : 3'000'000'000);) door.serve(10, [&](NodeId id, std::string_view) { heard += id == 17 ? 1 : 100; });
  // The rude one is cut off after 50 ms. On a slow computer that can be over already, and then the polite one was heard.
  if (now_ns() - t < 40'000'000 || !waits) CHECK(heard == !waits);
  while ((!heard || !door.kicked) && now_ns() - t < 3'000'000'000) door.flush(), door.serve(1, [&](NodeId, std::string_view) { heard++; });
  CHECK(heard == 1 && door.kicked == 1);
}
// Each question takes long to answer, so the last in line waits for more than the
// five seconds after which a silent client is cut off. It was not silent.
void long_line() {
  const int port = free_port();
  Door door(port, eight, true);
  std::vector<std::unique_ptr<Caller>> callers;
  for (int i = 0; i < 12; i++) callers.push_back(std::make_unique<Caller>(port)), door.serve(1000, [](NodeId, std::string_view) {});
  for (auto& c : callers) c->say(1);
  int heard = 0;
  for (int i = 0; i < 12; i++) door.serve(1000, [&](NodeId, std::string_view) { heard++, usleep(500'000); }), door.flush();
  CHECK(heard == 12);  // The first few have been silent since, and may be gone by now.
}
// One client asks again and again. Others connect, ask once and leave, so that
// there is always somebody new. It still waits for one turn of each at most.
void newcomers() {
  const int port = free_port();
  Door door(port, eight, true);
  Caller first(port);
  first.say(1);
  std::map<NodeId, std::unique_ptr<Caller>> others;
  NodeId next = 17;
  int waited = 0, heard = 0;
  for (int i = 0; i < 300; i++) {
    if (others.size() < 3) others[next] = std::make_unique<Caller>(port), others[next++]->say(1);
    door.serve(100, [&](NodeId id, std::string_view) {
      busy_wait(300'000);  // Longer than a round.
      if (id == 16) return heard++, waited = 0, first.say(1);
      others.erase(id);
      CHECK(++waited <= 6);
    });
    door.flush();
  }
  CHECK(heard > 40);
}
// Three clients that say nothing more for over five seconds. One takes what it is
// sent, as a trader whose large order is filled bit by bit. It stays. One never
// reads, though there is always something new for it. One is sent nothing.
void silence() {
  const int port = free_port();
  Door door(port, eight, false);
  Caller listens(port), hangs(port), idle(port);
  for (int i = 0; i < 3; i++) door.serve(1000, [](NodeId, std::string_view) {});
  door.send(17, std::string(4 << 20, 'x'));  // More than the kernel takes.
  size_t taken = 0;
  char text[1024];
  for (const i64 t = now_ns(); now_ns() - t < 6'500'000'000; usleep(20'000)) {
    door.send(16, "12345678"), door.send(17, "12345678");
    door.flush();
    if (ssize_t n = recv(listens.fd, text, sizeof text, MSG_DONTWAIT); n > 0) taken += size_t(n);
    door.serve(0, [](NodeId, std::string_view) {});
  }
  CHECK(door.kicked == 2);
  CHECK(taken > 0);
  door.send(16, "12345678"), door.flush();
  CHECK(recv(listens.fd, text, sizeof text, 0) > 0);
}
// A hundred people are at the door. It lets in many at a time, but not all: those who
// come back again and again would otherwise hold up everybody who is in.
void knocking() {
  const int port = free_port();
  Door door(port, eight, false);
  std::vector<std::unique_ptr<Caller>> callers;
  for (int i = 0; i < 100; i++) callers.push_back(std::make_unique<Caller>(port));
  usleep(100'000);
  door.serve(1000, [](NodeId, std::string_view) {});
  CHECK(door.size() > 30 && door.size() <= 64);
  door.serve(1000, [](NodeId, std::string_view) {});
  CHECK(door.size() == 100);
}
// While a client leaves much unread, its next question stays where it is, also
// one that is still in the kernel.
void not_asked() {
  const int port = free_port();
  Door door(port, eight, false);
  Caller c(port);
  door.serve(1000, [](NodeId, std::string_view) {});
  door.send(16, std::string(4 << 20, 'x')), door.flush();
  c.say(1);
  usleep(100'000);
  for (int i = 0; i < 10; i++) door.serve(1, [](NodeId, std::string_view) { CHECK(false); }), door.flush();
}
// The machine runs short of network buffers for a moment. That is no reason to
// hang up. macOS says so with ENOBUFS, which a full socket of this kind gives too.
void no_buffers() {
  int ends[2];
  CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, ends));
  Pipe pipe(ends[0]);
  for (int i = 0; i < 1'000'000 && !pipe.held(); i++) {
    pipe.put("12345678");
    CHECK(pipe.flush());
  }
  CHECK(pipe.held());
  close(ends[1]);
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
  named_by_the_clock(), full_for_a_while(), login_lost_with_the_lead();
  asking();
  in_parts(false), in_parts(true), parts_that_never_happened(), odd_parts();
  lost_in_parts(false), lost_in_parts(true);
  ahead_of_the_parts(5, true), ahead_of_the_parts(10, false);
  version_1(), a_name_is_a_time();
  far_behind();
  too_old(), too_slow(), first_of_two();
  for (size_t heard = 0; heard < 5; heard++) forgotten(heard);
  signal(SIGPIPE, SIG_IGN);
  turns(), all_at_once();
  hoarder(false), hoarder(true);
  long_line();
  newcomers(), silence(), not_asked(), knocking();
  no_buffers();
  for (u64 i = 0; i < worlds; i++, seed++) world(i < 3);
  printf("ok   %llu worlds, %llu kills, %llu jumps by snapshot, %llu commands lost to power cuts, %llu traders told so,\n     %llu packets that ended half way through a command, %llu programs that found another using their number,\n     %llu that went on without reports that were gone\n",
         (unsigned long long)worlds, (unsigned long long)all_kills, (unsigned long long)all_jumps, (unsigned long long)all_lost, (unsigned long long)all_refused, (unsigned long long)all_halves,
         (unsigned long long)all_taken_over, (unsigned long long)all_gone_on);
  if (worlds >= 40 && (!all_kills || !all_jumps || !all_lost || !all_refused || !all_halves || !all_taken_over || !all_gone_on)) return fprintf(stderr, "some faults never happened\n"), 1;
  return 0;
}
