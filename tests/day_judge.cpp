// Tests of the judge (src/day/judge.cpp). First it has to say KEPT about good runs of the
// real exchange code, with kills in them. Then the notes and the logs are forged, and it
// must notice and name the right promise. What it can not notice is written down here,
// field by field, and each such case is counted.
//
//   build/day_judge [FORGERIES] [SEED]      all tests
//   build/day_judge trace N SEED            its books alone, for tests/reference_match.py
//   build/day_judge big DIR LINES           a large made-up run on the disk, to time the judge with
#include <functional>
#include <random>

#include "venue_snapshot.hpp"
#define JUDGE_WITHOUT_MAIN
#include "day/judge.cpp"
using namespace flux::day;
using flux::Command;

#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), 1; \
  } while (0)

namespace {
struct Random {
  std::mt19937_64 rnd;
  explicit Random(u64 seed) : rnd(seed) {}
  u64 below(u64 n) { return rnd() % n; }
  bool one_in(u64 n) { return below(n) == 0; }
};
template <class T>
void put(std::string& s, const T& x) {
  s.append(reinterpret_cast<const char*>(&x), sizeof x);
}
template <class T>
void set(std::string& s, u64 i, const T& x) {
  memcpy(s.data() + i * sizeof x, &x, sizeof x);
}

Command command(u64 id, u64 target, i64 program, const TapeLine& l, u8 act) {
  Command c{};
  c.id = id, c.target = target, c.program = program, c.price = l.price, c.qty = l.qty, c.trader = l.trader, c.act = flux::Act(act), c.side = l.side, c.magic = flux::kCommandMagic;
  c.stock = l.stock;
  return c;
}

// ---- A made-up day.
struct Day {
  TapeHead head{};
  std::vector<TapeLine> lines;
  std::vector<TapeTrade> trades;
  std::vector<u32> id{0};  // Of each line: the trader's own number.
  std::string bytes() const {
    std::string body;
    for (auto& l : lines) put(body, l);
    for (auto& t : trades) put(body, t);
    TapeHead h = head;
    h.magic = kTapeMagic, h.lines = lines.size(), h.trades = trades.size(), h.crc = flux::crc32(body.data(), body.size());
    std::string out;
    put(out, h);
    return out + body;
  }
};
// What should trade is taken from `books`, which need not be the judge's.
template <class F>
Day make_day(u32 lines, u32 stocks, u32 traders, u64 seed, F&& trades_of) {
  Random r(seed);
  Day d;
  std::vector<u32> count(65536), may_live;
  d.head.standing = lines / 10, d.head.ticks = 100;
  i64 due = 34'200'000'000'000;
  for (u32 n = 1; n <= lines; n++) {
    TapeLine l{};
    if (n > d.head.standing) l.due = due += i64(r.below(4)) * 250'000;
    if (n == d.head.standing + 1) d.head.first = l.due;
    d.head.last = l.due;
    const u64 what = r.below(100);
    l.price = u32(1000 + r.below(20)), l.qty = u32(1 + r.below(30));
    l.side = u8(l.price < 1010 ? r.one_in(4) : !r.one_in(4));
    l.trader = u16(1 + r.below(traders)), l.stock = u16(1 + r.below(stocks));
    l.act = what < 40 ? Limit : what < 50 ? OnlyWait : what < 60 ? TradeNow : what < 63 ? Market : what < 80 ? Cancel : Replace;
    if (l.act == Market) l.price = 0;
    if (r.one_in(300)) l.qty = 0;
    if (l.act >= Cancel && may_live.empty()) l.act = Limit;
    if (l.act >= Cancel) {
      const size_t at = r.one_in(20) ? r.below(may_live.size()) : may_live.size() - 1 - r.below(std::min<size_t>(may_live.size(), 40));
      l.target = may_live[at];
      const TapeLine& t = d.lines[l.target - 1];
      l.trader = t.trader, l.stock = t.stock, l.side = t.side;
      if (r.one_in(30)) l.stock = u16(1 + r.below(stocks));  // Perhaps the wrong one. That is refused.
      if (l.act == Replace) l.qty = std::max<u32>(1, t.qty + 2 - std::min(t.qty + 2, u32(r.below(7)))), l.price = r.one_in(2) ? t.price : u32(1000 + r.below(20));
      else l.price = l.qty = 0;
      if (!r.one_in(10)) may_live.erase(may_live.begin() + i64(at));  // Otherwise it is meant again later, when it is gone.
    }
    if (l.act != Cancel && l.act != Market && l.act != TradeNow) may_live.push_back(n);
    d.id.push_back(++count[l.trader]);
    l.want = u32(d.trades.size());
    for (const TapeTrade& t : trades_of(l, n, d.id)) d.trades.push_back(t), l.wants++;
    d.lines.push_back(l);
  }
  return d;
}
// The trades as the exchange's own core makes them.
struct Core {
  flux::Matcher book;
  std::vector<flux::Event> events;
  std::map<std::pair<u16, u64>, u32> line;
  std::vector<TapeTrade> operator()(const TapeLine& l, u32 n, const std::vector<u32>& id) {
    events.clear();
    line[{l.trader, id[n]}] = n;
    book.apply(command(id[n], l.target ? id[l.target] : 0, 0, l, l.act), events);
    std::vector<TapeTrade> out;
    for (auto& e : events)
      if (e.what == flux::What::Traded && e.maker) out.push_back({line.at({e.trader, e.order}), u32(e.qty)});
    return out;
  }
};

// ---- A run: all that the judge gets, in memory.
struct Run {
  std::string tape, sent, ready, heard, faults = "none";  // `ready` empty: there is none.
  std::vector<Logged> log, copy;
  bool two = false, many = false;
  std::vector<std::string> seen;
  std::optional<double> speed = 1;
  std::optional<i64> allowed = 1000 * kMs;
  std::optional<u64> same_as;
  std::vector<std::string> raw, raw_copy;  // The files, if they are not to be written from `log`.
  u64 heard_rows() const { return heard.size() / sizeof(Heard); }
};
constexpr size_t kFile = 4096;
std::vector<std::string> files_of(const std::vector<Logged>& log) {
  std::vector<std::string> files(1);
  u64 seq = 0;
  for (auto& c : log) {
    flux::Rec r{};
    r.len = sizeof c, r.kind = flux::Frame, r.t = c.t, r.seq = ++seq;
    r.crc = flux::crc32(&c, sizeof c, flux::kSeed), r.head = flux::head_crc(r);
    if (files.back().size() + 96 + 8 > kFile) put(files.back(), flux::kNextFile), files.emplace_back();
    put(files.back(), r), put(files.back(), c);
  }
  files.emplace_back();  // One made ahead.
  for (auto& f : files) f.resize(kFile);
  return files;
}
template <class Books = PlainBook>
Verdict judge(const Run& r) {
  Notes n;
  n.tape = r.tape, n.sent = r.sent, n.heard = r.heard, n.faults = r.faults;
  if (!r.ready.empty()) n.ready = r.ready;
  const auto a = r.raw.empty() ? files_of(r.log) : r.raw, b = r.raw_copy.empty() ? files_of(r.copy) : r.raw_copy;
  n.logs.push_back({a.begin(), a.end()});
  if (r.two) n.logs.push_back({b.begin(), b.end()});
  n.seen = std::vector<View>(r.seen.begin(), r.seen.end());
  n.many = r.many, n.speed = r.speed, n.allowed = r.allowed, n.same_as = r.same_as;
  return Judge<Books>(n).run();
}
Logged logged(const Command& c) {
  Logged l;
  static_assert(sizeof l == sizeof c);
  memcpy(&l, &c, sizeof l);
  return l;
}

// ---- The real exchange code in a pretend world, with a player and price followers around it.
struct Player : flux::World {
  const Day& day;
  Run run;
  Random r;
  i64 clock = 1'000'000'000;
  std::vector<Command> log;
  std::unique_ptr<flux::VenueNode> venue;
  bool dead = false;  // What it says from now on reaches nobody.
  u32 life = 0;
  std::vector<bool> answered;
  std::vector<std::vector<i64>> session;  // Of each trader: the session of every report heard.
  u64 changes = 0;
  bool good = false;
  bool away = false, again = false;  // The second follower fell too far behind, and began again with a new book.

  Player(const Day& d, bool many, u64 seed) : day(d), r(seed), answered(d.lines.size() + 1), session(256) {
    run.tape = d.bytes(), run.many = many;
    run.sent.resize(d.lines.size() * 8);
    // The first follower is there from the start, the second joins later.
    run.seen.resize(2), see(0, {clock, 0, 0, 0, 0, 0, 0, Picture, 0, 0, 0, 0});
  }
  i64 now() override { return clock += 100; }
  void wake_at(i64) override {}
  void flush() override {}
  void append(std::string_view record) override {
    Command c;
    memcpy(&c, record.data(), sizeof c);
    log.push_back(c);
  }
  void see(size_t who, const Seen& s) {
    if (who == 0 || (!run.seen[1].empty() && !away)) put(run.seen[who], s);
  }
  void send(flux::NodeId to, std::string_view m) override {
    if (dead) return;
    if (to == flux::kLineA) return prices(m);
    if (to == flux::kLineB) return;
    Heard h;
    h.when = clock;
    memcpy(&h.told, m.data(), sizeof h.told);
    put(run.heard, h);
    if (h.told.what >= Welcome) return;
    auto& s = session[h.told.trader];
    if (h.told.number > s.size()) s.push_back(h.told.session);
    if (h.told.request) answered[line_of(h.told.trader, h.told.request)] = true;
  }
  void prices(std::string_view m) {
    flux::Packet h;
    std::string_view body;
    if (run.seen.empty() || !flux::read_packet(m, h, body) || (h.kind != flux::Pack::Data && h.kind != flux::Pack::Heartbeat)) return;
    if (h.first > changes + 1) ask_again(h.session, u32(h.first - changes - 1));
    if (h.kind == flux::Pack::Heartbeat) return;
    for (u32 i = 0; i < h.count; i++) {
      const flux::Md x = flux::md_at(body, i);
      changes = h.first + i;
      for (size_t who = 0; who < 2; who++) see(who, {clock, changes, x.t, x.qty, x.price, x.orders, x.stock, Change, u8(x.kind), x.side, x.last, 0});
    }
    if (!good) call(true);
  }
  // What a command did that was logged by an exchange that then died was never sent. The repair service has it.
  void ask_again(i64 now_in, u32 count) {
    struct Answer : Player {
      Player& to;
      explicit Answer(Player& p) : Player(p.day, false, 0), to(p) {}
      void send(flux::NodeId, std::string_view m) override { to.prices(m); }
    } answer(*this);
    flux::RepairNode repair(1 << 12, 1000);
    for (auto& c : log) repair.follow(c);
    std::string ask;
    flux::write_packet(ask, flux::Pack::AskRange, {now_in, 0, 0}, 0, changes + 1, nullptr, count);
    repair.receive(answer, 1, ask);
  }
  void call(bool now_good) {
    good = now_good;
    for (size_t who = 0; who < run.seen.size(); who++) see(who, {clock, changes, 0, 0, 0, 0, 0, now_good ? Good : NotGood, 0, 0, 0, 0});
  }
  void join() {
    if (run.seen.empty() || (!run.seen[1].empty() && !away)) return;
    away = false;
    std::string levels;
    u32 n = 0;
    venue->book().each_level_from(0, [&](u16 stock, u8 side, u32 price, u64 qty, u32 orders) { return put(levels, Seen{clock, changes, 0, qty, price, orders, stock, PictureLevel, 0, side, 0, 0}), n++, true; });
    put(run.seen[1], Seen{clock, changes, 0, 0, 0, n, 0, Picture, 0, 0, 0, 0});
    run.seen[1] += levels;
    if (good) put(run.seen[1], Seen{clock, changes, 0, 0, 0, 0, 0, Good, 0, 0, 0, 0});
  }
  std::map<std::pair<u16, u64>, u32> lines_by_id;
  u32 line_of(u16 trader, u64 id) {
    if (lines_by_id.empty())
      for (u32 n = 1; n <= day.lines.size(); n++) lines_by_id[{day.lines[n - 1].trader, day.id[n]}] = n;
    return lines_by_id.at({trader, id});
  }
  flux::NodeId connection(u16 trader) const { return 1000 * life + (run.many ? trader : 16); }

  void start() {
    life++, dead = false;
    venue = std::make_unique<flux::VenueNode>(1000);
    for (auto& c : log) venue->restore(c);
    venue->start(*this, "");
    for (u16 t = 1; t < 256; t++) {
      auto& s = session[t];
      if (std::none_of(day.lines.begin(), day.lines.end(), [&](auto& l) { return l.trader == t; })) continue;
      Command c = command(0, 0, 777, TapeLine{0, 0, 0, 0, 0, 0, 1, t, 0, 0}, Login);
      c.id = s.size() - (!s.empty() && r.one_in(3));  // Sometimes it asks for the last one again.
      c.target = c.id ? u64(s[c.id - 1]) : 0;
      venue->receive(*this, connection(t), {reinterpret_cast<const char*>(&c), sizeof c});
    }
    venue->wake(*this);
  }
  void send_line(u32 n) {
    const TapeLine& l = day.lines[n - 1];
    const Command c = command(day.id[n], l.target ? day.id[l.target] : 0, 777, l, l.act);
    venue->receive(*this, connection(l.trader), {reinterpret_cast<const char*>(&c), sizeof c});
  }
  void kill() {
    const i64 begin = clock;
    if (good) clock += 100 * kMs, call(false), clock += 150 * kMs;
    else clock += 250 * kMs;
    venue.reset();
    start();
    if (run.faults == "none") run.faults.clear();
    run.faults += text(begin) + " " + text(clock) + " kill exchange signal=9\n";
  }
  // Plays the tape. Dies `kills` times between logging something and saying so.
  Run play(int kills) {
    const u32 lines = u32(day.lines.size());
    std::set<u32> at;
    while (at.size() < size_t(kills)) at.insert(u32(1 + r.below(lines - 1)));
    start();
    for (u32 n = 1; n <= lines;) {
      std::vector<u32> batch;
      for (u64 k = 1 + r.below(6); k && n <= lines; k--) set(run.sent, n - 1, now()), batch.push_back(n++);
      if (run.many)  // On several connections they overtake each other. Those of one trader do not.
        for (int k = 0; k < 6; k++)
          if (size_t i = r.below(batch.size()); i && day.lines[batch[i] - 1].trader != day.lines[batch[i - 1] - 1].trader) std::swap(batch[i], batch[i - 1]);
      for (u32 k : batch) send_line(k);
      if (!at.empty() && *at.begin() < n) {
        at.erase(at.begin());
        dead = true;
        venue->wake(*this);
        kill();
        for (u32 k = 1; k < n; k++)
          if (!answered[k] || r.one_in(100)) send_line(k);  // Some that were done are sent again and refused.
      }
      clock += i64(r.below(4)) * 100'000;
      venue->wake(*this);
      if (n > lines / 2 && !away) join();
      if (n > lines / 3 * 2 && !again && !run.seen.empty() && !run.seen[1].empty()) see(1, {clock, changes, 0, 0, 0, 0, 0, NotGood, 0, 0, 0, 0}), away = again = true;
      if (n > lines / 4 * 3) join();
    }
    for (auto& c : log) run.log.push_back(logged(c));
    run.copy = run.log;
    return std::move(run);
  }
};

// ---- A second, much simpler exchange, for what the first can not show: many stocks, a wrong
// rule that it shares with the judge, and any order in the log. It never dies.
template <class Books = PlainBook>
Run simple_run(const Day& d, std::vector<u32> order = {}, std::vector<i64> sent = {}, std::vector<i64> told = {}) {
  Run run;
  run.tape = d.bytes();
  if (order.empty())
    for (u32 n = 1; n <= d.lines.size(); n++) order.push_back(n);
  Books books;
  std::vector<Said> said;
  std::vector<u64> made(65536);
  std::vector<Heard> heard;
  i64 clock = 1000;
  run.log.push_back({clock, 0, 0, 0, 0, 0, 0, Begin, 0, 0, kLoggedMagic});
  for (u16 t = 1; t < 256; t++) run.log.push_back({++clock, 0, 0, 7, 0, 0, t, Login, 0, 0, kLoggedMagic});
  run.sent.resize(d.lines.size() * 8);
  for (u32 n : order) {
    const TapeLine& l = d.lines[n - 1];
    const Logged c{clock += 1000, d.id[n], l.target ? d.id[l.target] : 0, 7, l.price, l.qty, l.trader, l.act, l.side, l.stock, kLoggedMagic};
    run.log.push_back(c);
    set(run.sent, n - 1, sent.empty() ? clock - 500 : sent[n - 1]);
    said.clear();
    books.apply({c.id, c.target, c.price, c.qty, c.trader, l.stock, c.act, c.side, n}, said);
    for (auto& s : said)
      if (s.what != Level) {
        const u64 number = ++made[s.trader];
        heard.push_back({told.empty() ? clock + 300 : told[n - 1], {number, c.t, s.order, s.request, s.request ? 7 : 0, s.qty, 1000, number > 1 ? 1000 : 0, s.price, s.open, s.trader, s.stock, s.what, s.why, s.side, s.maker, kToldMagic}});
      }
  }
  std::stable_sort(heard.begin(), heard.end(), [](auto& a, auto& b) { return a.when < b.when; });
  for (auto& h : heard) put(run.heard, h);
  return run;
}

// ---- The books, by hand. A line of text for each command: + taken, x trades, - canceled, = replaced, ! refused.
std::string play_by_hand(const std::vector<Ask>& all, Limits limits = {}) {
  PlainBook book(limits);
  std::vector<Said> said;
  std::string out;
  for (auto& a : all) {
    said.clear();
    book.apply(a, said);
    if (!out.empty()) out += " | ";
    std::string one;
    for (auto& s : said) {
      if (s.what == Level || (s.what == Traded && !s.maker)) continue;
      if (!one.empty()) one += " ";
      if (s.what == Accepted) one += "+" + text(s.order);
      if (s.what == Traded) one += text(s.qty) + "x" + text(s.order) + "@" + text(s.price);
      if (s.what == Canceled) one += "-" + text(s.order) + ":" + text(s.qty) + "?" + text(int(s.why));
      if (s.what == Replaced) one += "=" + text(s.order) + ">" + text(s.request) + ":" + text(s.open);
      if (s.what == Rejected) one += "!" + text(int(s.why));
    }
    out += one;
  }
  return out;
}
int by_hand() {
  // Trader 1 buys, trader 2 sells, unless it says otherwise. Every command has its own number.
  const auto in = [](u64 id, u16 trader, u8 side, u32 price, u32 qty, u8 act = Limit, u16 stock = 1) { return Ask{id, 0, price, qty, trader, stock, act, side}; };
  const auto on = [](u64 id, u16 trader, u64 target, u32 price, u32 qty, u8 act = Replace, u16 stock = 1) { return Ask{id, target, price, qty, trader, stock, act, 0}; };
  struct Case {
    const char* what;
    std::vector<Ask> asks;
    const char* want;
    Limits limits = {};
  };
  std::vector<Case> cases{
      {"the best price first, and the price is that of who waited", {in(1, 1, 0, 10, 5), in(2, 1, 0, 12, 5), in(3, 2, 1, 9, 7)}, "+1 | +2 | +3 5x2@12 2x1@10"},
      {"the oldest first at one price", {in(1, 2, 1, 10, 5), in(2, 3, 1, 10, 5), in(3, 1, 0, 10, 7)}, "+1 | +2 | +3 5x1@10 2x2@10"},
      {"what is left waits", {in(1, 2, 1, 10, 5), in(2, 1, 0, 11, 7), in(3, 2, 1, 11, 9)}, "+1 | +2 5x1@10 | +3 2x2@11"},
      {"trade now or cancel", {in(1, 2, 1, 10, 5), in(2, 1, 0, 10, 7, TradeNow), in(3, 2, 1, 1, 1, TradeNow)}, "+1 | +2 5x1@10 -2:2?2 | +3 -3:1?2"},
      {"a market order takes every price", {in(1, 2, 1, 10, 1), in(2, 2, 1, 900, 1), in(3, 1, 0, 0, 3, Market)}, "+1 | +2 | +3 1x1@10 1x2@900 -3:1?2"},
      {"only wait", {in(1, 2, 1, 10, 5), in(2, 1, 0, 10, 5, OnlyWait), in(3, 1, 0, 9, 5, OnlyWait)}, "+1 | !9 | +3"},
      {"nobody trades with themselves: the newer one gives way", {in(1, 2, 1, 10, 5), in(2, 1, 1, 10, 5), in(3, 1, 0, 10, 7)}, "+1 | +2 | +3 5x1@10 -3:2?3"},
      {"less at the same price keeps the place", {in(1, 2, 1, 10, 5), in(2, 3, 1, 10, 5), on(3, 2, 1, 10, 4), in(4, 1, 0, 10, 4)}, "+1 | +2 | =1>3:4 | +4 4x3@10"},
      {"more at the same price loses it", {in(1, 2, 1, 10, 5), in(2, 3, 1, 10, 5), on(3, 2, 1, 10, 6), in(4, 1, 0, 10, 4)}, "+1 | +2 | =1>3:6 | +4 4x2@10"},
      {"another price loses it, and may trade", {in(1, 2, 1, 10, 5), in(2, 1, 0, 8, 3), on(3, 2, 1, 8, 5)}, "+1 | +2 | =1>3:5 3x2@8"},
      {"a new quantity counts what traded", {in(1, 2, 1, 10, 10), in(2, 1, 0, 10, 4), on(3, 2, 1, 10, 10), on(4, 2, 3, 10, 4)}, "+1 | +2 4x1@10 | =1>3:6 | -3:6?4"},
      {"an only-wait order stays one", {in(1, 2, 1, 10, 5, OnlyWait), in(2, 1, 0, 8, 3), on(3, 2, 1, 8, 5), in(4, 1, 0, 10, 5)}, "+1 | +2 | !9 | +4 5x1@10"},
      {"cancel, and what is not there", {in(1, 1, 0, 10, 5), on(2, 2, 1, 0, 0, Cancel), on(3, 1, 1, 0, 0, Cancel, 2), on(4, 1, 1, 0, 0, Cancel), on(5, 1, 1, 0, 0, Cancel)}, "+1 | !8 | !18 | -1:5?1 | !8"},
      {"a replace for another stock", {in(1, 1, 0, 10, 5, Limit, 2), on(2, 1, 1, 10, 4), in(3, 2, 1, 10, 5, Limit, 2)}, "+1 | !18 | +3 5x1@10"},
      {"a stock of its own", {in(1, 2, 1, 10, 5), in(2, 1, 0, 10, 5, Limit, 2)}, "+1 | +2"},
      {"bad numbers", {in(1, 1, 0, 0, 5), in(2, 1, 0, 1u << 30, 5), in(3, 1, 0, 10, 0), in(4, 1, 0, 10, 1'000'000'001), in(5, 1, 2, 10, 5), in(6, 1, 0, 10, 5, 6), in(7, 1, 0, 10, 5, Limit, 0)},
       "!5 | !5 | !6 | !6 | !7 | !7 | !17"},
      {"a full house", {in(1, 2, 1, 10, 5), in(2, 1, 0, 9, 5), in(3, 1, 0, 10, 5), in(4, 1, 0, 10, 5, TradeNow)}, "+1 | +2 | !10 | +4 5x1@10", {1u << 30, 2, 1u << 14}},
  };
  Case many{"no more than 1,000 trades", {}, nullptr};
  std::string want;
  for (u32 n = 1; n <= 1001; n++) many.asks.push_back(in(n, 2, 1, 10, 1)), want += "+" + text(n) + " | ";
  many.asks.push_back(in(2000, 1, 0, 10, 1001)), want += "+2000";
  for (u32 n = 1; n <= 1000; n++) want += " 1x" + text(n) + "@10";
  want += " -2000:1?15";
  many.want = want.c_str();
  cases.push_back(many);
  for (auto& c : cases)
    if (const auto got = play_by_hand(c.asks, c.limits); got != c.want) return fprintf(stderr, "by hand: %s\n  is      %.300s\n  must be %.300s\n", c.what, got.c_str(), c.want), 1;
  printf("ok   %zu small cases by hand\n", cases.size());
  return 0;
}

// ---- Forged notes.
struct Forged {
  std::string what;
  std::function<void(Run&)> how;
  Word word;
  int promise;
  std::string says;  // A piece of what it must say.
};
std::string words(const Verdict& v) {
  std::string s = std::string(name(v.word)) + " " + text(v.promise) + " line " + text(v.line) + " " + v.why;
  for (auto& x : v.unknown) s += " [not known: " + x + "]";
  for (auto& x : v.stopped) s += " [stopped: " + x + "]";
  return s;
}
bool is(const std::string& what, const Verdict& v, Word word, int promise, const std::string& says = "") {
  const std::string w = words(v);
  if (v.word == word && (word == Word::NotKnown || v.promise == promise) && w.find(says) != std::string::npos) return true;
  fprintf(stderr, "FAIL %s\n  must be %s %d ... %s\n  is      %s\n", what.c_str(), name(word), promise, says.c_str(), w.c_str());
  return false;
}
// The first row of `file` for which this holds, counted from `from`.
template <class T, class F>
u64 find_row(const std::string& file, F&& f, u64 from = 0) {
  for (u64 i = from; i < file.size() / sizeof(T); i++)
    if (const T x = row<T>(file, i); f(x)) return i;
  throw std::runtime_error("this test needs a row that the run does not have");
}
template <class T>
void change_row(std::string& file, u64 i, const std::function<void(T&)>& f) {
  T x = row<T>(file, i);
  f(x);
  set(file, i, x);
}
template <class T>
void drop_row(std::string& file, u64 i) { file.erase(i * sizeof(T), sizeof(T)); }
template <class T>
void swap_rows(std::string& file, u64 i, u64 k) {
  const T a = row<T>(file, i), b = row<T>(file, k);
  set(file, i, b), set(file, k, a);
}
bool is_order(const Logged& c) { return c.trader && c.act != Login; }
// The place of the n-th order in the log.
size_t order_at(const std::vector<Logged>& log, u64 n) {
  for (size_t i = 0; i < log.size(); i++)
    if (is_order(log[i]) && --n == 0) return i;
  throw std::runtime_error("not so many orders");
}
void both(Run& r, const std::function<void(std::vector<Logged>&)>& f) { f(r.log), f(r.copy); }
void mend_tape(Run& r) {  // So that only what was changed on it can be noticed.
  TapeHead h = row<TapeHead>(r.tape, 0);
  h.crc = flux::crc32(r.tape.data() + sizeof h, r.tape.size() - sizeof h);
  set(r.tape, 0, h);
}
void change_line(Run& r, u32 n, const std::function<void(TapeLine&)>& f) {
  TapeLine l;
  memcpy(&l, r.tape.data() + 64 + (n - 1) * 32, sizeof l);
  f(l);
  memcpy(r.tape.data() + 64 + (n - 1) * 32, &l, sizeof l);
  mend_tape(r);
}

void change_head(Run& r, const std::function<void(TapeHead&)>& f) {
  TapeHead h = row<TapeHead>(r.tape, 0);
  f(h), set(r.tape, 0, h);
}
// Changes the sixth record of the log's second file, and mends its checksums.
void change_record(Run& r, const std::function<void(flux::Rec&)>& f) {
  r.raw = files_of(r.log);
  char* at = r.raw[1].data() + 5 * 96;
  flux::Rec rec;
  memcpy(&rec, at, sizeof rec), f(rec);
  rec.crc = flux::crc32(at + sizeof rec, rec.len, flux::kSeed), rec.head = flux::head_crc(rec), memcpy(at, &rec, sizeof rec);
}

int by_name(const Run& good) {
  const u64 rows = good.heard_rows(), lines = good.sent.size() / 8;
  const auto answer = [](const Heard& h) { return h.told.what < Welcome && h.told.request; };
  const auto trade = [](const Heard& h) { return h.told.what == Traded; };
  const u64 some = find_row<Heard>(good.heard, answer, rows / 2), traded = find_row<Heard>(good.heard, trade, rows / 2);
  const auto told = [&](u64 i, std::function<void(Told&)> f) { return [=](Run& r) { change_row<Heard>(r.heard, i, [&](Heard& h) { f(h.told); }); }; };
  const size_t mid = order_at(good.log, lines / 2);
  const auto in_log = [&](std::function<void(Logged&)> f) { return [=](Run& r) { both(r, [&](auto& log) { f(log[mid]); }); }; };
  std::vector<Forged> all{
      {"a report is dropped", [&](Run& r) { drop_row<Heard>(r.heard, some); }, Word::Broken, 3, "and never number"},
      {"the last report is dropped", [&](Run& r) { u64 i = rows - 1; while (row<Heard>(r.heard, i).told.what >= Welcome) i--; drop_row<Heard>(r.heard, i); }, Word::Stopped, 8, "never heard"},
      {"nobody heard anything", [](Run& r) { r.heard.clear(); }, Word::NotKnown, 0, "no trader heard anything"},
      {"a report that the log does not give", [&](Run& r) { Heard h = row<Heard>(r.heard, find_row<Heard>(r.heard, answer, rows - 5)); h.when = row<Heard>(r.heard, rows - 1).when, h.told.number += 1000, put(r.heard, h); }, Word::Broken, 3, "gives this trader only"},
      {"a report without a number", told(some, [](Told& t) { t.number = 0; }), Word::Broken, 3, "no number"},
      {"one share more was told", told(traded, [](Told& t) { t.qty++; }), Word::Broken, 3, "the quantity is"},
      {"another price was told", told(traded, [](Told& t) { t.price ^= 1; }), Word::Broken, 3, "the price is"},
      {"another stock was told", told(some, [](Told& t) { t.stock++; }), Word::Broken, 3, "the stock is"},
      {"something was told where nothing should be", told(some, [](Told& t) { t.zero[4] = 1; }), Word::Broken, 3, "something in it is wrong"},
      {"another reason was told", told(some, [](Told& t) { t.why ^= 1; }), Word::Broken, 3, "the reason is"},
      {"another session was told", told(some, [](Told& t) { t.session++; }), Word::Broken, 3, "the session is"},
      {"the session before is wrong", told(some, [](Told& t) { t.previous++; }), Word::Broken, 3, "the session before is"},
      {"another time was told", told(some, [](Told& t) { t.t++; }), Word::Broken, 3, "the time is"},
      {"a repeat says something else", [&](Run& r) { Heard h = row<Heard>(r.heard, some); h.told.open++, h.when = row<Heard>(r.heard, rows - 1).when, put(r.heard, h); }, Word::Broken, 3, "what is left is"},
      {"a welcome miscounts the commands", [&](Run& r) { change_row<Heard>(r.heard, find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome && h.told.request; }), [](Heard& h) { h.told.order++; }); }, Word::Broken, 3, "wrong count"},
      {"a welcome has forgotten reports", [&](Run& r) { change_row<Heard>(r.heard, find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome && h.told.request; }), [](Heard& h) { h.told.request = 0, h.told.order = 0, h.told.open = 0; }); }, Word::Broken, 3, "has forgotten"},
      {"a welcome with a wrong session for its last report", [&](Run& r) { change_row<Heard>(r.heard, find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome; }), [](Heard& h) { h.told.previous++; }); }, Word::Broken, 3, "a wrong session for report"},
      {"a welcome with a price", [&](Run& r) { change_row<Heard>(r.heard, find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome; }), [](Heard& h) { h.told.price = 5; }); }, Word::Broken, 3, "that no exchange says"},
      {"a welcome with a stock", [&](Run& r) { change_row<Heard>(r.heard, find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome; }), [](Heard& h) { h.told.stock = 1; }); }, Word::Broken, 3, "that no exchange says"},
      {"a welcome with something where nothing should be", [&](Run& r) { change_row<Heard>(r.heard, find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome; }), [](Heard& h) { h.told.zero[0] = 1; }); }, Word::Broken, 3, "that no exchange says"},
      {"a notice of no known kind", [&](Run& r) { change_row<Heard>(r.heard, find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome; }), [](Heard& h) { h.told.what = 9; }); }, Word::Broken, 3, "no known kind"},
      {"a welcome from an older session than its reports", [&](Run& r) {
         const i64 first = r.log[0].t;
         change_row<Heard>(r.heard, find_row<Heard>(r.heard, [&](auto& w) {  // One that counts a report from a later session.
           if (w.told.what != Welcome) return false;
           for (u64 i = 0; i < rows; i++)
             if (const Told t = row<Heard>(r.heard, i).told; t.what < Welcome && t.trader == w.told.trader && t.number == w.told.request) return t.session != first;
           return false;
         }), [&](Heard& h) { h.told.session = first; });
       }, Word::Broken, 3, "an older session"},
      {"a welcome from another session", [&](Run& r) { change_row<Heard>(r.heard, find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome; }), [](Heard& h) { h.told.session--; }); }, Word::Broken, 3, "session"},
      {"a welcome from a session that never began", [&](Run& r) { change_row<Heard>(r.heard, find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome; }), [](Heard& h) { h.told.session += i64(1) << 50; }); }, Word::Broken, 3, "from a time that is not in the log"},
      {"the times of what was heard go back", [&](Run& r) { change_row<Heard>(r.heard, some, [](Heard& h) { h.when = 5; }); }, Word::NotKnown, 0, "go back"},
      {"a hole in the notes", [&](Run& r) { set(r.heard, some, Heard{}); }, Word::NotKnown, 0, "go back"},
      {"half a row", [](Run& r) { r.heard.resize(r.heard.size() - 7); }, Word::NotKnown, 0, "middle of a row"},

      {"a line is missing in the log", [&](Run& r) { both(r, [&](auto& log) { log.erase(log.begin() + i64(mid)); }); }, Word::Broken, 1, "which is too early"},
      {"a line is twice in the log", [&](Run& r) { both(r, [&](auto& log) { Logged c = log[mid]; c.t++, log.insert(log.begin() + i64(mid) + 1, c); }); }, Word::Broken, 1, "which was there before"},
      {"two lines changed places", [&](Run& r) { both(r, [&](auto& log) { size_t k = mid; while (!is_order(log[k + 1]) || log[k + 1].trader == log[k].trader) k++; std::swap(log[k], log[k + 1]), std::swap(log[k].t, log[k + 1].t); }); }, Word::Broken, 1, "belongs"},
      {"an order is for another price", in_log([](Logged& c) { c.price ^= 1; }), Word::Broken, 1, "the price is"},
      {"an order means another one", in_log([](Logged& c) { c.target ^= 1; }), Word::Broken, 1, "the order it means"},
      {"an order from another program", in_log([](Logged& c) { c.program++; }), Word::Broken, 1, "not the newest"},
      {"an order that nobody sent", [&](Run& r) { both(r, [&](auto& log) { Logged c = log.back(); c.t++, c.id++, log.push_back(c); }); }, Word::Broken, 1, "not on the tape"},
      {"an order from nobody", in_log([](Logged& c) { c.trader = 0; }), Word::Broken, 1, "from nobody"},
      {"a mark that says something", [&](Run& r) { both(r, [](auto& log) { log[0].qty = 1; }); }, Word::Broken, 1, "from nobody"},
      {"two times in the log are the same", [&](Run& r) { both(r, [&](auto& log) { log[mid].t = log[mid - 1].t; }); }, Word::Broken, 1, "do not go up"},
      {"what the exchange answered is not in its log", [&](Run& r) { both(r, [&](auto& log) { log.resize(mid); }); }, Word::Broken, 3, ""},
      {"a login is gone", [&](Run& r) { both(r, [](auto& log) { log.erase(std::find_if(log.begin(), log.end(), [](auto& c) { return c.act == Login; })); }); }, Word::Broken, 1, "not the newest"},
      {"a login names a report that never was", [&](Run& r) { both(r, [](auto& log) { std::find_if(log.begin(), log.end(), [](auto& c) { return c.act == Login; })->id = 9; }); }, Word::Broken, 3, "was let in"},
      {"a mark is gone", [&](Run& r) { both(r, [](auto& log) { auto i = std::find_if(log.begin() + 1, log.end(), [](auto& c) { return c.act == Begin; }); log.erase(i); }); }, Word::Broken, 3, "session"},
      {"the log is empty", [](Run& r) { r.log.clear(), r.copy.clear(), r.heard.clear(), r.seen.clear(); }, Word::NotKnown, 0, "no order in the log"},
      {"the log holds other things", [&](Run& r) { both(r, [&](auto& log) { log[mid].magic++; }); }, Word::Broken, 1, "not a command"},
      {"an order for another stock", in_log([](Logged& c) { c.stock++; }), Word::Broken, 1, "the stock is"},
      {"a mark for a stock", [&](Run& r) { both(r, [](auto& log) { log[0].stock = 1; }); }, Word::Broken, 1, "from nobody"},

      {"the two copies differ", [&](Run& r) { r.copy[mid].qty++; }, Word::Broken, 6, "differ at record"},
      {"the second copy lacks its end", [](Run& r) { r.copy.resize(r.copy.size() - 3); }, Word::Stopped, 6, "copy 2 did not get the last 3"},
      {"the first copy lacks its end", [](Run& r) { r.log.resize(r.log.size() - 3); }, Word::Stopped, 6, "copy 1 did not get the last 3"},
      {"the second copy is empty", [](Run& r) { r.copy.clear(); }, Word::NotKnown, 0, "no record of the two copies"},
      {"a damaged record", [](Run& r) { r.raw = files_of(r.log), r.raw[1][500] ^= 4; }, Word::Broken, 1, "is damaged"},
      {"the log jumps over a number", [](Run& r) { change_record(r, [](flux::Rec& rec) { rec.seq++; }); }, Word::Broken, 1, "jumps to record"},
      {"a record of another length", [](Run& r) { change_record(r, [](flux::Rec& rec) { rec.len = 40; }); }, Word::Broken, 1, "not a command"},
      {"a damaged command", [](Run& r) { r.raw = files_of(r.log), r.raw[1][5 * 96 + 48 + 36] ^= 4; }, Word::Broken, 1, "is damaged"},
      {"a damaged record in the second copy", [](Run& r) { r.raw_copy = files_of(r.copy), r.raw_copy[1][500] ^= 4; }, Word::Broken, 6, "is damaged"},
      {"a file of the log is gone", [](Run& r) { r.raw = files_of(r.log), r.raw[1].clear(); }, Word::Broken, 1, "missing"},
      {"the first file is gone", [](Run& r) { r.raw = files_of(r.log), r.raw[0].clear(); }, Word::NotKnown, 0, "how it began"},
      {"a log that was made from a snapshot", [](Run& r) { r.raw = files_of(r.log), std::fill_n(r.raw[0].begin(), 960, '\0'); }, Word::NotKnown, 0, "the log of copy 1 begins with record 11"},
      {"a second log that was made from a snapshot", [](Run& r) { r.raw_copy = files_of(r.copy), std::fill_n(r.raw_copy[0].begin(), 960, '\0'); }, Word::NotKnown, 0, "the log of copy 2 begins with record 11"},
      {"a hole in the log", [](Run& r) { r.raw = files_of(r.log), std::fill_n(r.raw[1].begin() + 960, 96, '\0'); }, Word::Broken, 1, "goes on behind it"},
      {"the end of a file is gone", [](Run& r) { r.raw = files_of(r.log), std::fill(r.raw[1].begin() + 960, r.raw[1].end(), '\0'); }, Word::Broken, 1, "in a later file"},

      {"a line without a note", [&](Run& r) { set(r.sent, lines / 2, i64(0)); }, Word::NotKnown, 0, "no note that it was sent"},
      {"the notes of what was sent go back", [&](Run& r) { set(r.sent, lines / 2, i64(1)); }, Word::NotKnown, 0, "was sent before line"},
      {"sent before time began", [](Run& r) { set(r.sent, 0, i64(-5)); }, Word::NotKnown, 0, "before time began"},
      {"answered before it was sent", [&](Run& r) { for (u64 i = lines / 2; i < lines; i++) set(r.sent, i, row<i64>(r.sent, i) + 1000'000 * kMs); }, Word::NotKnown, 0, "answered before it was sent"},
      {"the notes are of another tape", [](Run& r) { r.sent.resize(r.sent.size() - 8); }, Word::NotKnown, 0, "not for this tape"},

      {"a bit of the tape", [](Run& r) { r.tape[200] ^= 1; }, Word::NotKnown, 0, "is damaged"},
      {"the tape is cut short", [](Run& r) { r.tape.resize(r.tape.size() - 32); }, Word::NotKnown, 0, "not a whole tape"},
      {"the head of a tape has something where nothing should be", [](Run& r) { change_head(r, [](TapeHead& h) { h.zero = 1; }); }, Word::NotKnown, 0, "makes no sense"},
      {"a tape in unknown money", [](Run& r) { change_head(r, [](TapeHead& h) { h.ticks = 7; }); }, Word::NotKnown, 0, "makes no sense"},
      {"a tape that begins at another time", [](Run& r) { change_head(r, [](TapeHead& h) { h.first--; }); }, Word::NotKnown, 0, "other times than its lines"},
      {"a tape that ends at another time", [](Run& r) { change_head(r, [](TapeHead& h) { h.last++; }); }, Word::NotKnown, 0, "other times than its lines"},
      {"a line of the tape is no order", [](Run& r) { change_line(r, 3, [](TapeLine& l) { l.act = Login; }); }, Word::NotKnown, 0, "is not an order"},
      {"a line of the tape expects trades from behind its end", [](Run& r) { change_line(r, 3, [](TapeLine& l) { l.want = 1u << 30, l.wants = 1; }); }, Word::NotKnown, 0, "expects trades that are not there"},
      {"a line of the tape means an order of somebody else", [&](Run& r) {
         u32 n = 2;
         while (row<TapeLine>(r.tape.substr(64), n - 1).trader == row<TapeLine>(r.tape.substr(64), 0).trader) n++;
         change_line(r, n, [](TapeLine& l) { l.act = Cancel, l.target = 1; });
       }, Word::NotKnown, 0, "of another trader"},
      {"a tape that trades otherwise", [&](Run& r) { r.tape[r.tape.size() - 4] ^= 1, mend_tape(r); }, Word::Broken, 4, "as the tape says"},
      {"a tape that expects one trade less", [&](Run& r) { u32 n = 1; for (bool done = false; !done; n++) change_line(r, n, [&](TapeLine& l) { if (l.wants) l.wants--, done = true; }); }, Word::Broken, 4, "as the tape says"},
      {"a tape that expects one trade more", [&](Run& r) { change_line(r, 1, [](TapeLine& l) { l.want = 0, l.wants = 1; }); }, Word::Broken, 4, "as the tape says"},
      {"the trades and books of another run", [](Run& r) { r.same_as = 12345; }, Word::Broken, 4, "not those of the other run"},
      {"a tape that goes back in time", [&](Run& r) { change_line(r, u32(lines) - 1, [](TapeLine& l) { l.due -= 1'000'000'000; }); }, Word::NotKnown, 0, "impossible time"},
      {"a tape that means later orders", [&](Run& r) { change_line(r, 1, [](TapeLine& l) { l.act = Cancel, l.target = 5; }); }, Word::NotKnown, 0, "not there"},

      {"a kill that hit nothing", [](Run& r) { r.faults += "5 6 kill copy1\n"; }, Word::NotKnown, 0, "nobody outside saw"},
      {"a kill with a kind word for proof", [](Run& r) { r.faults += "5 6 kill copy1 said-goodbye\n"; }, Word::NotKnown, 0, "nobody outside saw"},
      {"a cut that let everything through", [](Run& r) { r.faults += "5 6 cut copies bytes=0\n"; }, Word::NotKnown, 0, "nobody outside saw"},
      {"a freeze that is a kill", [](Run& r) { r.faults += "5 6 freeze copy1 signal=9\n"; }, Word::NotKnown, 0, "nobody outside saw"},
      {"a fault of no known kind", [](Run& r) { r.faults += "5 6 flood cellar bytes=7\n"; }, Word::NotKnown, 0, "nobody outside saw"},
      {"a line about a fault that says nothing", [](Run& r) { r.faults += "yesterday\n"; }, Word::NotKnown, 0, "can not be read"},
      {"an empty list of faults", [](Run& r) { r.faults = "\n"; }, Word::NotKnown, 0, "is empty"},
      {"a kill before the day", [](Run& r) { r.faults += "5 6 kill exchange signal=9\n"; }, Word::NotKnown, 0, "no order was due or on its way during this fault: 5 6"},
      {"a kill after the day", [&](Run& r) { const i64 t = row<Heard>(r.heard, rows - 1).when + 1; r.faults += text(t) + " " + text(t + 5) + " kill exchange signal=9\n"; }, Word::NotKnown, 0, "no order was due or on its way during this fault"},
      {"lost prices before the day", [](Run& r) { r.faults += "5 6 lose prices packets=9\n"; }, Word::NotKnown, 0, "no order was due"},
      {"one kill that counts twice", [](Run& r) { r.faults += r.faults.substr(0, r.faults.find('\n') + 1); }, Word::NotKnown, 0, "in the list twice"},
      {"two copies that differ in the last field", [&](Run& r) { r.copy[mid].magic ^= 1u << 15; }, Word::Broken, 6, "differ at record"},
      {"two copies that differ in the first field", [&](Run& r) { r.copy[mid].t++; }, Word::Broken, 6, "differ at record"},
      {"an order that does something else", in_log([](Logged& c) { c.act = c.act == Limit ? OnlyWait : Limit; }), Word::Broken, 1, "the act is"},
      {"an order for the other side", in_log([](Logged& c) { c.side ^= 1; }), Word::Broken, 1, "the side is"},
      {"an order for more", in_log([](Logged& c) { c.qty++; }), Word::Broken, 1, "the quantity is"},
      {"an order from another trader", in_log([](Logged& c) { c.trader ^= 64; }), Word::Broken, 1, "the trader is"},
      {"an order with another number", in_log([](Logged& c) { c.id++; }), Word::Broken, 1, "the trader's number is"},
      {"another side was told", told(some, [](Told& t) { t.side ^= 1; }), Word::Broken, 3, "the side is"},
      {"another request was told", told(some, [](Told& t) { t.request++; }), Word::Broken, 3, "the request is"},
      {"another order was told", told(some, [](Told& t) { t.order++; }), Word::Broken, 3, "the order is"},
      {"another program was told", told(some, [](Told& t) { t.program++; }), Word::Broken, 3, "the program is"},
      {"who waited is told the wrong way round", told(traded, [](Told& t) { t.maker ^= 1; }), Word::Broken, 3, "who waited is"},
      {"a trade is told as a cancel", told(traded, [](Told& t) { t.what = Canceled; }), Word::Broken, 3, "what it is about is"},
      {"a report with another mark", told(some, [](Told& t) { t.magic++; }), Word::Broken, 3, "the mark is"},
      {"a refusal does not excuse a lost report", [&](Run& r) {
         // The last report before a welcome is gone, and in place of the welcome stands a refusal that names
         // it. Only one that says "I no longer have it" would explain that.
         const u64 at = find_row<Heard>(r.heard, [](auto& h) { return h.told.what == Welcome && h.told.request; });
         Heard no = row<Heard>(r.heard, at);
         const auto lost = [&](const Heard& h) { return h.told.what < Welcome && h.told.trader == no.told.trader && h.told.number == no.told.request; };
         no.told.what = Refused, no.told.why = AlreadyDone, no.told.qty = no.told.request;
         no.told.previous = row<Heard>(r.heard, find_row<Heard>(r.heard, lost)).told.session;
         set(r.heard, at, no);
         std::string rest;
         for (u64 i = 0; i < rows; i++)
           if (const Heard h = row<Heard>(r.heard, i); !lost(h)) put(rest, h);
         r.heard = rest;
       }, Word::Broken, 3, "and never number"},
      {"a hole just before the last record", [](Run& r) {
         r.raw = files_of(r.log);
         size_t file = r.raw.size() - 1;
         while (all_zero(r.raw[file])) file--;
         size_t end = 0;
         while (end + 96 <= r.raw[file].size() && r.raw[file][end]) end += 96;
         if (end < 192) throw std::runtime_error("this test needs two records in the last file");
         std::fill_n(r.raw[file].begin() + i64(end) - 192, 96, '\0');
       }, Word::Broken, 1, "goes on behind it"},
      {"longer than allowed", [](Run& r) { r.allowed = 200 * kMs; }, Word::Stopped, 8, "are allowed"},
  };
  if (!good.seen.empty()) {
    const u64 seen_rows = good.seen[0].size() / sizeof(Seen);
    const auto change = [](const Seen& s) { return s.did == Change; };
    const u64 one = find_row<Seen>(good.seen[0], change, seen_rows / 2), half = find_row<Seen>(good.seen[0], [](auto& s) { return s.did == Change && !s.last; });
    const auto saw = [&](std::function<void(Seen&)> f) { return [=](Run& r) { change_row<Seen>(r.seen[0], one, f); }; };
    const std::vector<Forged> prices{
        {"a price change is dropped", [=](Run& r) { drop_row<Seen>(r.seen[0], one); }, Word::Broken, 5, "came after change"},
        {"a price change comes twice", [=](Run& r) { r.seen[0].insert(one * sizeof(Seen), r.seen[0].substr(one * sizeof(Seen), sizeof(Seen))); }, Word::Broken, 5, "came after change"},
        {"a price change says another price", saw([](Seen& s) { s.price++; }), Word::Broken, 5, "is not what the log gives"},
        {"a price change says other shares", saw([](Seen& s) { s.qty++; }), Word::Broken, 5, "is not what the log gives"},
        {"a price change for another stock", saw([](Seen& s) { s.stock++; }), Word::Broken, 5, "is not what the log gives"},
        {"half a command passes for all of it", saw([](Seen& s) { s.last ^= 1; }), Word::Broken, 5, "is not what the log gives"},
        {"more changes than there were", [](Run& r) { Seen s = row<Seen>(r.seen[0], r.seen[0].size() / sizeof(Seen) - 1); s.did = Change, s.number += 1, put(r.seen[0], s); }, Word::Broken, 5, "gives only"},
        {"a follower stops early", [=](Run& r) { r.seen[0].resize(one * sizeof(Seen)); }, Word::Stopped, 5, "never got the last"},
        {"a follower saw nothing", [](Run& r) { r.seen[0].clear(); }, Word::NotKnown, 0, "saw nothing"},
        {"a follower never trusts its prices", [](Run& r) {
           for (auto& f : r.seen)
             for (u64 i = 0; i < f.size() / sizeof(Seen); i++) change_row<Seen>(f, i, [](Seen& s) { if (s.did == Good) s.did = NotGood; });
         }, Word::NotKnown, 0, "ever called its prices good"},
        {"half a command is called good", [=](Run& r) { Seen s = row<Seen>(r.seen[0], half); s.did = Good, r.seen[0].insert((half + 1) * sizeof s, std::string(reinterpret_cast<char*>(&s), sizeof s)); }, Word::Broken, 5, "half way"},
        {"good at another change", [=](Run& r) { change_row<Seen>(r.seen[0], find_row<Seen>(r.seen[0], [](auto& s) { return s.did == Good; }), [](Seen& s) { s.number--; }); }, Word::Broken, 5, "and it had"},
        // While the exchange was dead it stops calling them good. Take that row away, and nothing old was
        // called good, because there was nothing newer. So here everything comes 200 ms late instead.
        {"old prices are called good", [=](Run& r) { for (u64 i = one; i < r.seen[0].size() / sizeof(Seen); i++) change_row<Seen>(r.seen[0], i, [](Seen& s) { s.when += 200 * kMs; }); }, Word::Broken, 5, "called old prices good"},
        {"prices that are 150 ms too old are called good", [=](Run& r) { for (u64 i = one; i < r.seen[0].size() / sizeof(Seen); i++) change_row<Seen>(r.seen[0], i, [](Seen& s) { s.when += 150 * kMs; }); }, Word::Broken, 5, "called old prices good"},
        {"and 100 ms are not", [=](Run& r) { for (u64 i = one; i < r.seen[0].size() / sizeof(Seen); i++) change_row<Seen>(r.seen[0], i, [](Seen& s) { s.when += 100 * kMs; }); }, Word::Kept, 0, ""},
        {"good again, long after somebody knew better, and then nothing more", [=](Run& r) {
           const u64 whole = find_row<Seen>(r.seen[0], [](auto& s) { return s.did == Change && s.last; }, one);
           r.seen[0].resize((whole + 1) * sizeof(Seen));
           Seen s{};
           s.when = row<Seen>(r.seen[0], whole).when + 1, s.number = row<Seen>(r.seen[0], whole).number, s.did = NotGood, put(r.seen[0], s);
           s.when += 60'000 * kMs, s.did = Good, put(r.seen[0], s);
         }, Word::Broken, 5, "called old prices good"},
        {"a first book with a wrong number of shares", [](Run& r) { change_row<Seen>(r.seen[1], 1, [](Seen& s) { s.qty++; }); }, Word::Broken, 5, "has a wrong price"},
        {"a first book with a price of another stock", [](Run& r) { change_row<Seen>(r.seen[1], 1, [](Seen& s) { s.stock += 9; }); }, Word::Broken, 5, "has a wrong price"},
        {"a first book without one price", [](Run& r) { drop_row<Seen>(r.seen[1], 1), change_row<Seen>(r.seen[1], 0, [](Seen& s) { s.orders--; }); }, Word::Broken, 5, "and there were"},
        {"a first book with one price twice", [](Run& r) { set(r.seen[1], 2, row<Seen>(r.seen[1], 1)); }, Word::Broken, 5, "has a wrong price"},
        {"a first book from half way", [=](Run& r) { r.seen[1] = r.seen[0].substr(half * sizeof(Seen)); change_row<Seen>(r.seen[1], 0, [](Seen& s) { s.did = Picture; }); }, Word::Broken, 5, "middle of a command"},
        {"a first book that ends too early", [](Run& r) { r.seen[1].resize(2 * sizeof(Seen)); }, Word::Broken, 5, "ends too early"},
        {"half a row of a follower", [](Run& r) { r.seen[0].resize(r.seen[0].size() - 7); }, Word::NotKnown, 0, "middle of a row"},
        {"a follower goes back", [=](Run& r) { Seen s = row<Seen>(r.seen[0], one); s.did = Picture, s.number -= 3, put(r.seen[0], s), change_row<Seen>(r.seen[0], r.seen[0].size() / sizeof s - 1, [&](Seen& x) { x.when = i64(1) << 60; }); }, Word::Broken, 5, "went back"},
        {"a row of no known kind", saw([](Seen& s) { s.did = 9; }), Word::Broken, 5, "no known kind"},
        {"the times of a follower go back", saw([](Seen& s) { s.when = 1; }), Word::NotKnown, 0, "go back"},
    };
    all.insert(all.end(), prices.begin(), prices.end());
  }
  int bad = 0;
  for (auto& f : all) {
    Run r = good;
    f.how(r);
    bad += !is(f.what, judge(r), f.word, f.promise, f.says);
  }
  // What is missing altogether.
  const auto files = files_of(good.log);
  const auto without = [&](const char* what, const std::function<void(Notes&)>& f, const char* says) {
    Notes n;
    n.tape = good.tape, n.sent = good.sent, n.heard = good.heard, n.faults = good.faults, n.speed = 1, n.allowed = 1000 * kMs, n.seen = std::vector<View>{}, n.logs = {{files.begin(), files.end()}};
    f(n);
    bad += !is(what, Judge<>(n).run(), *says ? Word::NotKnown : Word::Kept, 0, says);
  };
  without("nothing is missing", [](Notes&) {}, "");
  without("no tape", [](Notes& n) { n.tape.reset(); }, "the tape is missing");
  without("no notes of what was sent", [](Notes& n) { n.sent.reset(); }, "notes are missing");
  without("no notes of what was heard", [](Notes& n) { n.heard.reset(); }, "notes are missing");
  without("no word about faults", [](Notes& n) { n.faults.reset(); }, "nobody said which faults");
  without("no word about followers", [](Notes& n) { n.seen.reset(); }, "followers are missing");
  without("no log", [](Notes& n) { n.logs.clear(); }, "the log is missing");
  without("no word about the speed", [](Notes& n) { n.speed.reset(); }, "nobody said the speed");
  without("no word about how long it may stop", [](Notes& n) { n.allowed.reset(); }, "how long trading may stop");
  without("one copy of a pair", [](Notes& n) { n.of_a_pair = true; }, "the other one is missing");
  without("both copies of a pair", [](Notes& n) { n.of_a_pair = true, n.logs.push_back(n.logs[0]); }, "");
  without("three copies", [](Notes& n) { n.logs.push_back(n.logs[0]), n.logs.push_back(n.logs[0]); }, "more than two copies");
  if (bad) return 1;
  printf("ok   %zu forgeries by name, each with the right promise\n", all.size() + 10);
  return 0;
}

// ---- Forgeries at random. Which changes can nobody notice? This is the whole list.
struct Bit {
  int part;  // 0 heard, 1 sent, 2 log, 3 one copy of two, 4 tape, 5 seen.
  u64 row, at;  // Which row, and which byte of it.
};
// The reason why a change may pass, or nothing if it has to be noticed.
std::string excuse(const Run& good, const Run& bad, const Bit& b) {
  if (b.part == 0) {
    const Told is = row<Heard>(bad.heard, b.row).told, was = row<Heard>(good.heard, b.row).told;
    if (b.at < 8) return "when something was heard, if that is still possible";
    if (was.what >= Welcome && is.what >= Welcome) {
      if (is.t != was.t) return "the time inside a welcome or a refusal, which nothing repeats";
      if (is.qty != was.qty) return "how much was forgotten, in a welcome or a refusal, within one session";
      if (is.why != was.why && is.why != None && was.why != None) return "the reason of a refusal, if it is another real one";
      if (is.request != was.request) return "the count of reports in a refusal, if commands and orders are the same there";
      if (is.trader != was.trader) return "whose welcome it was, if both had done the same";
    }
  }
  if (b.part == 1) return "when something was sent, if that is still possible";
  if (b.part == 2) {
    const Logged c = bad.log[b.row], old = good.log[b.row];
    if (old.act == Login && c.act == Login && old.trader && c.trader == old.trader) {
      if (c.t != old.t) return "the time of a login";
      if (c.price != old.price || c.qty != old.qty || c.side != old.side || c.stock != old.stock) return "what a login does not use";
    }
  }
  if (b.part == 4 && b.at < 64) {  // The head. The rest is under its checksum.
    if (b.at == 48) return "that the tape is from Nasdaq";
  }
  if (b.part == 5) {
    const Seen s = row<Seen>(good.seen[0], b.row);
    if (b.at < 8) return "when a price was seen, if that is still possible";
    if ((s.did == Good || s.did == NotGood) && b.at >= 16 && b.at != 42) return "what is not used in a row that only says good or not good";
    if (s.did == Picture && b.at >= 16 && (b.at < 36 || b.at > 40) && b.at != 42) return "what is not used in the first row of a book";
    if (s.did == NotGood || s.did == Good) return "one word more or less about being good, if that is still possible";
  }
  return "";
}
int at_random(const Run& good, u64 times, u64 seed) {
  Random r(seed);
  std::map<std::string, u64> passed, seen;
  std::map<std::string, std::map<std::string, u64>> said;
  u64 noticed = 0, bad_ones = 0;
  const char* names[] = {"heard", "sent", "log", "one copy", "tape", "seen"};
  // Which promise is it about? A changed log is noticed at the tape, or by what was heard or seen.
  const std::set<int> right[] = {{3}, {}, {1, 3, 5}, {6}, {}, {5}};
  const auto came_before = [&](u64 at) {
    const Told t = row<Heard>(good.heard, at).told;
    for (u64 k = 0; k < at; k++)
      if (row<Heard>(good.heard, k).told == t) return true;
    return false;
  };
  for (u64 i = 0; i < times; i++) {
    Run run = good;
    Bit b{int(r.below(good.seen.empty() ? 5 : 6)), 0, 0};
    if (b.part == 1 && !r.one_in(5)) b.part = 0;
    const int kind = int(r.below(10));  // Mostly one bit. Sometimes a whole row.
    std::string what;
    const auto change = [&](std::string& file, size_t size) {
      b.row = r.below(file.size() / size);
      if (kind == 0 && b.row + 1 < file.size() / size) {
        const std::string a = file.substr(b.row * size, size), c = file.substr((b.row + 1) * size, size);
        file.replace(b.row * size, 2 * size, c + a);
        what = "swap";
        return;
      }
      if (kind == 1) return void((what = "drop", file.erase(b.row * size, size)));
      if (kind == 2) return void((what = "twice", file.insert(b.row * size, file.substr(b.row * size, size))));
      b.at = r.below(size);
      file[b.row * size + b.at] ^= char(1 << r.below(8)), what = "bit";
    };
    const auto change_log = [&](std::vector<Logged>& log) {
      std::string all;
      for (auto& c : log) put(all, c);
      change(all, sizeof(Logged));
      log.resize(all.size() / sizeof(Logged));
      memcpy(log.data(), all.data(), all.size());
    };
    if (b.part == 0) change(run.heard, sizeof(Heard));
    if (b.part == 1) b.row = r.below(run.sent.size() / 8), b.at = r.below(8), run.sent[b.row * 8 + b.at] ^= char(1 << r.below(8)), what = "bit";
    if (b.part == 2) change_log(run.log), run.copy = run.log;
    if (b.part == 3) change_log(r.one_in(2) ? run.log : run.copy);
    if (b.part == 4) b.at = r.one_in(2) ? r.below(64) : r.below(run.tape.size()), run.tape[b.at] ^= char(1 << r.below(8)), what = "bit";
    if (b.part == 5) change(run.seen[0], sizeof(Seen));
    const Verdict v = judge(run);
    const std::string part = names[b.part];
    seen[part]++;
    if (v.word != Word::Kept) {
      noticed++;
      said[part][std::string(name(v.word)) + (v.word == Word::NotKnown ? "" : " " + text(v.promise))]++;
      // STOPPED is right when the end is missing. BROKEN must name the right promise.
      // A copy that has its last record twice has more than the other, and there it is the log that is wrong.
      const bool at_the_end = b.part == 3 && what == "twice" && b.row + 1 == good.log.size() && v.promise == 1;
      if (v.word == Word::Broken && !right[b.part].contains(v.promise) && !at_the_end) bad_ones++, fprintf(stderr, "FAIL %s %s row %llu byte %llu: the wrong promise: %s\n", what.c_str(), part.c_str(), (unsigned long long)b.row, (unsigned long long)b.at, words(v).c_str());
      continue;
    }
    std::string why;
    if (what == "bit") why = excuse(good, run, b);
    else if (what == "twice" && b.part == 0) why = "a report or a welcome that is repeated as it was";
    else if (b.part == 0 && row<Heard>(good.heard, b.row).told.what >= Welcome) why = "a welcome or a refusal more or less, or a moment earlier";
    else if (what == "swap" && b.part == 0 && (row<Heard>(good.heard, b.row).told.trader != row<Heard>(good.heard, b.row + 1).told.trader || row<Heard>(good.heard, b.row + 1).told.what >= Welcome)) why = "two traders who heard something in the same moment";
    else if (what == "swap" && b.part == 0 && (came_before(b.row) || came_before(b.row + 1))) why = "a repeat that came a moment earlier or later";
    else if (what == "drop" && b.part == 0 && b.row && row<Heard>(good.heard, b.row).told.number <= 1000000) {
      // A report that came twice, and one of the two is gone.
      const Told t = row<Heard>(good.heard, b.row).told;
      u64 same = 0;
      for (u64 k = 0; k < good.heard_rows(); k++) same += row<Heard>(good.heard, k).told == t;
      if (same > 1) why = "a report that is there once more";
    } else if (b.part == 5 && row<Seen>(good.seen[0], b.row).did >= Good && row<Seen>(good.seen[0], b.row).did <= NotGood) why = "one word more or less about being good, if that is still possible";
    else if (b.part == 5 && what == "drop" && b.row == 0) why = "that a follower began with an empty book";
    else if (b.part == 5 && what == "twice" && row<Seen>(good.seen[0], b.row).did == Picture) why = "the same first book twice";
    else if ((b.part == 2 || b.part == 3) && good.log[b.row].act == Login && b.part == 2) why = "a login more or less that changes nothing";
    if (why.empty()) bad_ones++, fprintf(stderr, "FAIL %s in %s, row %llu byte %llu, was not noticed\n", what.c_str(), part.c_str(), (unsigned long long)b.row, (unsigned long long)b.at);
    else passed[why]++;
    if (bad_ones > 20) break;
  }
  u64 excused = 0;
  for (auto& [why, n] : passed) excused += n;
  for (auto& [part, all] : said) {
    printf("       %-8s %5llu:", part.c_str(), (unsigned long long)seen[part]);
    for (auto& [w, n] : all) printf(" %s %llu,", w.c_str(), (unsigned long long)n);
    printf("\n");
  }
  for (auto& [why, n] : passed) printf("       can not be noticed, %llu times: %s\n", (unsigned long long)n, why.c_str());
  if (bad_ones || noticed + excused != times) return printf("FAIL %llu forgeries\n", (unsigned long long)bad_ones), 1;
  printf("ok   %llu forgeries at random, seed %llu: %llu noticed, %llu can not be. Missed by mistake: 0, so at most %s of them (95%% limit)\n", (unsigned long long)times, (unsigned long long)seed,
         (unsigned long long)noticed, (unsigned long long)excused, percent(limit95(double(times))).c_str());
  return 0;
}

// ---- A wrong rule that the exchange and the judge share. Only the sums can tell.
template <int How>
struct WrongBook : PlainBook {
  using PlainBook::PlainBook;
  void apply(const Ask& a, std::vector<Said>& out) {
    const size_t before = out.size();
    if (How == 4 && a.act == Cancel && open(a.trader, a.target)) {  // Says so and does nothing.
      const u32 left = open(a.trader, a.target);
      out.push_back({a.target, a.id, left, 1000, 0, a.trader, a.stock, Canceled, Asked, a.side, 0, a.line});
      return;
    }
    PlainBook::apply(a, out);
    for (size_t i = before; i < out.size(); i++) {
      Said& s = out[i];
      if (How == 0 && s.what == Traded && s.maker && s.qty > 1) s.qty--;               // A share vanishes in a trade.
      if (How == 1 && s.what == Canceled && s.qty > 1) s.qty--;                          // And in a cancel.
      if (How == 2 && s.what == Traded && !s.maker) s.price++;                           // The money is not the same.
      if (How == 3 && s.what == Replaced) s.open++;                                      // A share appears in a replace.
      if (How == 6 && s.what == Replaced) s.qty--, s.open--;                             // The book keeps one more than it says.
      if (How == 5 && s.what == Accepted && s.qty > 1) s.open--;                         // It does not begin whole.
    }
  }
};
template <int How>
bool shared_mistake(Day d, const char* says) {
  d.trades.clear();  // Or the tape would tell.
  for (auto& l : d.lines) l.want = l.wants = 0;
  return is("a wrong rule in both, kind " + text(How), judge<WrongBook<How>>(simple_run<WrongBook<How>>(d)), Word::Broken, 7, says);
}

int other_runs(u64 seed) {
  PlainBook books;
  std::vector<Said> said;
  const Day d = make_day(600, 5, 9, seed, [&](const TapeLine& l, u32 n, const std::vector<u32>& id) {
    said.clear();
    books.apply({id[n], l.target ? id[l.target] : 0, l.price, l.qty, l.trader, l.stock, l.act, l.side, n}, said);
    std::vector<TapeTrade> out;
    for (auto& s : said)
      if (s.what == Traded && s.maker) out.push_back({s.line, u32(s.qty)});
    return out;
  });
  const Run good = simple_run(d);
  const Verdict v = judge(good);
  CHECK(is("many stocks", v, Word::Kept, 0));
  CHECK(v.stocks.size() == 5 && v.different == 0 && v.expected == 600);
  {
    Run r = good;
    r.same_as = v.fingerprint;
    const Verdict again = judge(r);
    CHECK(is("the same fingerprint again", again, Word::Kept, 0));
    CHECK(again.compared_fingerprint);
    r.many = true;
    CHECK(is("a fingerprint with many connections", judge(r), Word::NotKnown, 0, "can not be compared"));
  }
  {
    Run r = good;
    r.log[400].stock ^= 1;
    CHECK(is("another stock", judge(r), Word::Broken, 1, "the stock is"));
    r = good;
    r.log[400].magic = kBeforeStocks;
    CHECK(is("two formats", judge(r), Word::Broken, 1, "not a command"));
    r = good;
    for (auto& c : r.log) c.magic = kBeforeStocks;
    CHECK(is("a log that can not say which stock", judge(r), Word::NotKnown, 0, "before there were stocks"));
  }
  // A recorded day may trade otherwise for reasons of its own. That is counted, and the word stays.
  {
    Run r = good;
    TapeHead h = row<TapeHead>(r.tape, 0);
    h.from = From::Nasdaq;
    set(r.tape, 0, h);
    r.tape[r.tape.size() - 4] ^= 1, mend_tape(r);
    const Verdict other = judge(r);
    CHECK(is("a recorded day", other, Word::Kept, 0));
    CHECK(other.different == 1 && other.first_different && other.from_nasdaq);
    // Every trade is another one. Lines without a trade may not make that look like a good result.
    for (u64 i = 0; i < h.trades; i++) r.tape[64 + h.lines * 32 + i * 8] ^= 1;
    r.tape[r.tape.size() - 4] ^= 1, mend_tape(r);
    const Verdict none = judge(r);
    CHECK(none.different == none.with_trades && none.with_trades > 50 && none.with_trades < none.expected / 2);
    Notes n;
    n.logs.resize(1);
    CHECK(in_words(none, n).find("as the tape expects: 0 of " + text(none.with_trades)) != std::string::npos);
  }
  CHECK(shared_mistake<0>(d, "were left"));
  CHECK(shared_mistake<1>(d, "it was canceled with"));
  CHECK(shared_mistake<2>(d, "not for the same money"));
  CHECK(shared_mistake<3>(d, "it was replaced by one for"));
  CHECK(shared_mistake<5>(d, "begin whole"));
  // Two that are only seen at the end, when the reports and the book are put side by side.
  Day few;
  few.head.ticks = 100, few.head.first = few.head.last = 5;
  few.lines = {{5, 0, 10, 9, 0, 0, 1, 1, Limit, 0}, {5, 0, 10, 9, 0, 0, 1, 2, Limit, 1}, {5, 0, 8, 9, 0, 0, 1, 1, Limit, 0}, {5, 3, 0, 0, 0, 0, 1, 1, Cancel, 0}};
  few.id = {0, 1, 1, 2, 3};
  CHECK(shared_mistake<4>(few, "orders waiting, and the reports leave"));
  few.lines[3] = {5, 3, 8, 9, 0, 0, 1, 1, Replace, 0};
  CHECK(shared_mistake<6>(few, "leave it open with"));

  // Sent, but the exchange never came back.
  {
    Run r = good;
    r.same_as = v.fingerprint;  // Of the whole run. This one stopped, so other books are no broken promise.
    const u64 cut = r.log.size() - 50;
    const i64 last = r.log[cut].t;
    r.log.resize(cut);
    while (row<Heard>(r.heard, r.heard_rows() - 1).when > last) r.heard.resize(r.heard.size() - sizeof(Heard));
    CHECK(is("the end was never answered", judge(r), Word::Stopped, 8, "50 lines were sent and are not in the log"));
    CHECK(!judge(r).compared_fingerprint);
    for (u64 n = 550; n < 600; n++) set(r.sent, n, i64(0));
    CHECK(is("the end was never sent", judge(r), Word::NotKnown, 0, "50 lines were never sent"));
  }
  // A line sent before the last fault was over, and answered 11 s after.
  {
    Run r = good;
    const i64 first_sent = row<i64>(r.sent, 0);
    r.faults = text(first_sent) + " " + text(first_sent) + " kill exchange signal=9";
    for (u64 i = 0; i < r.heard_rows(); i++) change_row<Heard>(r.heard, i, [](Heard& h) { h.when += 11'000 * kMs; });
    CHECK(is("answered far too late", judge(r), Word::Stopped, 8, "after the last fault was over"));
    // 8 s are allowed. And the last fault is the one that was over last, wherever it stands in the list.
    r.allowed = 60'000 * kMs;
    for (u64 i = 0; i < r.heard_rows(); i++) change_row<Heard>(r.heard, i, [](Heard& h) { h.when -= 3'000 * kMs; });
    CHECK(is("answered after 8 s", judge(r), Word::Kept, 0));
    r.faults = text(first_sent + 1) + " " + text(first_sent + 6'000 * kMs) + " freeze exchange state=T\n" + r.faults;
    for (u64 i = 0; i < r.heard_rows(); i++) change_row<Heard>(r.heard, i, [](Heard& h) { h.when += 4'000 * kMs; });
    CHECK(is("12 s after the first fault, and 6 s after the last", judge(r), Word::Kept, 0));
  }
  // What it says about a run in which one side never heard of a trade. It may not claim that the sums are right,
  // or that the fault did no harm.
  {
    Run r = good;
    while (row<Heard>(r.heard, r.heard_rows() - 1).told.what != Traded) r.heard.resize(r.heard.size() - sizeof(Heard));
    r.heard.resize(r.heard.size() - sizeof(Heard));
    r.faults = text(row<i64>(r.sent, 5)) + " " + text(row<i64>(r.sent, 9)) + " kill exchange signal=9";
    Notes n;
    n.logs.resize(1);
    const Verdict half = judge(r), whole = judge(good);
    CHECK(is("a trade that one side never heard of", half, Word::Stopped, 8, "never heard"));
    const std::string says = in_words(half, n);
    CHECK(says.find("not added up") != std::string::npos && says.find("nothing appeared") == std::string::npos);
    CHECK(says.find("1 faults\n") != std::string::npos && says.find("broke a promise") == std::string::npos);
    CHECK(in_words(whole, n).find("nothing appeared or vanished") != std::string::npos);
    r = good, r.faults = text(row<i64>(r.sent, 5)) + " " + text(row<i64>(r.sent, 9)) + " kill exchange signal=9";
    CHECK(in_words(judge(r), n).find("1 faults, 0 broke a promise. That still allows 95%") != std::string::npos);
    // Judging ended in the middle, so nothing may sound like a result.
    r = good, change_row<Heard>(r.heard, r.heard_rows() / 2, [](Heard& h) { h.when = 5; });
    CHECK(in_words(judge(r), n).find("fingerprint") == std::string::npos);
  }
  // Told of a trade before the order that made it was sent. The clock or the notes are wrong.
  {
    Day two;
    two.head.ticks = 100, two.head.last = 50 * kMs;
    two.lines = {{0, 0, 10, 1, 0, 0, 1, 1, Limit, 0}, {50 * kMs, 0, 10, 1, 0, 0, 1, 2, Limit, 1}}, two.id = {0, 1, 1};
    Run r = simple_run(two, {}, {5'000 * kMs, 5'050 * kMs}, {5'000 * kMs + 1000, 5'050 * kMs + 1000});
    CHECK(is("two orders and a trade", judge(r), Word::Kept, 0));
    swap_rows<Heard>(r.heard, 1, 2), change_row<Heard>(r.heard, 1, [](Heard& h) { h.when = 5'001 * kMs; });
    CHECK(is("a trade before its order", judge(r), Word::NotKnown, 0, "line 2 was answered before it was sent"));
  }
  // A quiet day: one order, and 3 s later another one. A fault between them hit nobody.
  {
    Day two;
    two.head.ticks = 100, two.head.last = 3'000 * kMs;
    two.lines = {{0, 0, 10, 1, 0, 0, 1, 1, Limit, 0}, {3'000 * kMs, 0, 10, 1, 0, 0, 1, 2, Limit, 1}}, two.id = {0, 1, 1};
    Run r = simple_run(two, {}, {5'000 * kMs, 8'000 * kMs}, {5'020 * kMs, 8'001 * kMs});
    const auto with = [&](i64 from, i64 to, const char* what) { return r.faults = text(from * kMs) + " " + text(to * kMs) + what, judge(r); };
    CHECK(is("a kill while nobody trades", with(6'000, 6'100, " kill exchange signal=9"), Word::NotKnown, 0, "no order was due or on its way"));
    CHECK(is("a kill just before an order is due", with(7'900, 7'901, " kill exchange signal=9"), Word::Kept, 0));
    CHECK(is("a kill with an order on its way", with(5'010, 5'011, " kill exchange signal=9"), Word::Kept, 0));
    // An order was due while it lasted, but the player stood still and came to it long after.
    two.head.last = 1'050 * kMs, two.lines[1].due = 1'050 * kMs;
    r = simple_run(two, {}, {5'000 * kMs, 8'000 * kMs}, {5'020 * kMs, 8'001 * kMs}), r.allowed = 9'000 * kMs;
    CHECK(is("a kill with an order due", with(6'000, 6'100, " kill exchange signal=9"), Word::Kept, 0));
    put(r.ready, i64(5'000 * kMs)), put(r.ready, i64(8'000 * kMs));
    CHECK(is("a kill while the player stood still", with(6'000, 6'100, " kill exchange signal=9"), Word::NotKnown, 0, "no order was due or on its way"));
    CHECK(is("prices are lost while nobody trades", with(6'000, 6'100, " lose prices packets=9"), Word::Kept, 0));
  }
  // Two runs that differ only in a price, or only in what waits at the end, have two fingerprints.
  {
    const auto print = [](std::vector<TapeLine> lines) {
      Day x;
      x.head.ticks = 100, x.head.first = x.head.last = 5, x.lines = lines, x.id = {0, 1, 1, 2};
      return judge(simple_run(x)).fingerprint;
    };
    const TapeLine buy{5, 0, 10, 1, 0, 0, 1, 1, Limit, 0}, sell{5, 0, 9, 1, 0, 0, 1, 2, Limit, 1}, rest{5, 0, 5, 3, 0, 0, 1, 1, Limit, 0};
    TapeLine dearer = buy, more = rest, cheaper = rest;
    dearer.price++, more.qty++, cheaper.price--;
    const std::set<u64> all{print({buy, sell, rest}), print({dearer, sell, rest}), print({buy, sell, more}), print({buy, sell, cheaper})};
    CHECK(all.size() == 4);
  }
  // Reports that the exchange had said it no longer has.
  {
    Run r = good;
    // One that is the last for its trader from that command, or the count in the refusal would be of half a command.
    u64 from = r.heard_rows() / 2;
    const auto next = [&] { return row<Heard>(r.heard, find_row<Heard>(r.heard, [&](auto& h) { return h.told.trader == row<Heard>(r.heard, from).told.trader; }, from + 1)).told; };
    while (next().t == row<Heard>(r.heard, from).told.t) from++;
    const u16 who = row<Heard>(r.heard, from).told.trader;
    Heard no = row<Heard>(r.heard, from);
    const Told gone = no.told;
    u64 open = 0, taken = 0;
    {  // What it would say at that point.
      PlainBook b;
      for (auto& c : r.log)
        if (is_order(c) && c.t <= gone.t) said.clear(), b.apply({c.id, c.target, c.price, c.qty, c.trader, c.stock, c.act, c.side, 0}, said), taken = c.trader == who ? c.id : taken;
      open = b.waiting(who);
    }
    no.told = {0, 5, taken, gone.number, 0, gone.number, 1000, 1000, 0, u32(open), who, 0, Refused, UnknownReport, 0, 0, kToldMagic};
    set(r.heard, from, no);
    CHECK(is("reports were forgotten, and it was said", judge(r), Word::NotKnown, 0, "had forgotten reports"));
  }
  // One bad order of things that only shows with many connections: line 1 was answered
  // before line 2 was sent, and stands behind it in the log.
  {
    Day two;
    two.head.ticks = 100, two.head.standing = 0, two.head.first = two.head.last = 5;
    two.lines = {{5, 0, 10, 1, 0, 0, 1, 1, Limit, 0}, {5, 0, 10, 1, 0, 0, 1, 2, Limit, 1}};
    two.id = {0, 1, 1};
    Run r = simple_run(two, {2, 1}, {100, 200}, {150, 250});
    r.many = true;
    CHECK(is("answered first, and behind in the log", judge(r), Word::Broken, 2, "answered before another one was sent"));
    // Sent at about the same time: either order is right.
    r = simple_run(two, {2, 1}, {100, 140}, {150, 145});
    r.many = true;
    CHECK(is("at about the same time", judge(r), Word::Kept, 0));
    r.many = false;
    CHECK(is("the same with one connection", judge(r), Word::Broken, 1, "belongs"));
    // Three, and the one that was sent last is not the one just before it.
    Day three = two;
    three.lines.push_back({5, 0, 10, 1, 0, 0, 1, 3, Limit, 0}), three.id.push_back(1);
    r = simple_run(three, {2, 3, 1}, {100, 200, 90}, {150, 250, 260});
    r.many = true;
    CHECK(is("answered first, and two places behind in the log", judge(r), Word::Broken, 2, "answered before another one was sent"));
    // One after the other in the log, but never at a moment when it mattered.
    r = simple_run(two, {1, 2}, {100, 100}, {150, 150});
    r.many = true, r.log.pop_back();
    r.heard.resize(sizeof(Heard));
    CHECK(is("nothing to compare", judge(r), Word::NotKnown, 0, "their order was not checked"));
  }
  {
    TapeLine quote{5, 0, 10, 1, 0, 0, 1, 1, Limit, 0};
    Day one;
    one.head.ticks = 100, one.head.first = one.head.last = 5;
    one.lines = {quote}, one.id = {0, 1};
    CHECK(is("no trade at all", judge(simple_run(one)), Word::NotKnown, 0, "nothing was traded"));
    CHECK(is("an empty tape", judge(simple_run(Day{{0, 0, 0, 0, 0, 0, From::MadeUp, 100, 0, 0}, {}, {}, {0}})), Word::NotKnown, 0, "the tape is empty"));
  }
  printf("ok   many stocks, many connections, a stop, %d wrong rules that the judge shares\n", 7);
  return 0;
}

// Real stops, counted from when a line was due and not from when it was sent.
int stops() {
  Day d;
  d.head.ticks = 100, d.head.first = 0, d.head.last = 900 * kMs;
  std::vector<i64> sent, told;
  // One line each millisecond. The exchange is dead from 300 to 550, and the player can not send meanwhile.
  for (u32 n = 1; n <= 901; n++) {
    d.lines.push_back({i64(n - 1) * kMs, 0, 10, 1, 0, 0, 1, u16(1 + n % 2), Limit, u8(n % 2)}), d.id.push_back((n + 1) / 2);
    const i64 due = 5'000 * kMs + i64(n - 1) * kMs / 2, dead = due > 5'150 * kMs && due < 5'400 * kMs;
    sent.push_back(dead ? 5'400 * kMs : due + 1000), told.push_back((dead ? 5'400 * kMs : due) + 100'000);
  }
  Run r = simple_run(d, {}, sent, told);
  r.speed.reset();
  Verdict v = judge(r);
  CHECK(is("a stop that only the speed shows", v, Word::NotKnown, 0, "nobody said the speed") && v.stops.empty());  // Counted from the sending, nothing seems to have happened.
  r.speed = 2;
  v = judge(r);
  CHECK(v.word == Word::Kept && v.stops.size() == 1 && v.late > 380 && v.late < 420);
  CHECK(v.longest >= 249 * kMs && v.longest <= 251 * kMs && v.latest >= 248 * kMs && v.latest <= 251 * kMs);
  r.allowed = 260 * kMs;
  CHECK(judge(r).word == Word::Kept);
  r.allowed = 240 * kMs;
  CHECK(is("a stop that is too long", judge(r), Word::Stopped, 8, "are allowed"));
  {  // The player is slow at first: what is due in the first 100 ms goes out then. The others tell when it was due.
    Run slow = r;
    slow.allowed = 1000 * kMs;
    for (u32 n = 0; n < 200; n++) set(slow.sent, n, 5'100 * kMs);
    for (u64 i = 0; i < slow.heard_rows(); i++) change_row<Heard>(slow.heard, i, [](Heard& h) { h.when = std::max(h.when, 5'100 * kMs + 1000); });
    const Verdict w = judge(slow);
    CHECK(w.word == Word::Kept && w.late > v.late + 90 && w.late < v.late + 110);
  }
  {  // The same stop, and the player notes when it came to each line. It was on time, so the exchange stood still.
    Run x = r;
    const i64 begin = 5'000 * kMs;
    x.ready.resize(x.sent.size());
    const auto due = [&](u32 n) { return begin + i64(n - 1) * kMs / 2; };
    for (u32 n = 1; n <= 901; n++) set(x.ready, n - 1, due(n));
    Verdict w = judge(x);
    CHECK(is("the exchange stood still", w, Word::Stopped, 8, "are allowed") && w.player_late == 0 && w.surely == w.longest);
    // It came to nothing in that time, because it stood still itself. Then nobody knows.
    for (u32 n = 1; n <= 901; n++) if (sent[n - 1] == 5'400 * kMs) set(x.ready, n - 1, 5'400 * kMs);
    w = judge(x);
    CHECK(is("the player stood still", w, Word::NotKnown, 0, "the player itself came late") && w.player_late > 248 * kMs && w.surely == 0);
    x.allowed = 260 * kMs;
    CHECK(is("the player stood still, but not for too long", judge(x), Word::Kept, 0));
    // It stood still for 100 ms, and the exchange for the rest.
    x.allowed = 140 * kMs;
    for (u32 n = 1; n <= 901; n++) if (sent[n - 1] == 5'400 * kMs) set(x.ready, n - 1, std::max(due(n), 5'250 * kMs));
    w = judge(x);
    CHECK(is("both stood still", w, Word::Stopped, 8, "are allowed") && w.surely > 149 * kMs && w.surely < 152 * kMs);
    x.allowed = 160 * kMs;
    CHECK(is("both stood still, for less", judge(x), Word::NotKnown, 0, "only 150 ms are surely"));
    x.allowed = 1000 * kMs, x.faults = text(5'160 * kMs) + " " + text(5'170 * kMs) + " freeze exchange state=T";
    CHECK(is("a freeze while the player waited for the exchange", judge(r = x), Word::Kept, 0));
    x = r, set(x.ready, 7, i64(0));
    CHECK(is("sent, and the player never came to it", judge(x), Word::NotKnown, 0, "line 8 was sent before the player came to it"));
    x = r, set(x.ready, 7, row<i64>(x.sent, 7) + 1);
    CHECK(is("sent before the player came to it", judge(x), Word::NotKnown, 0, "line 8 was sent before the player came to it"));
    x = r, x.ready.resize(x.ready.size() - 8);
    CHECK(is("notes of another tape", judge(x), Word::NotKnown, 0, "came to each line are not for this tape"));
    r.ready.clear(), r.faults = "none", r.allowed = 240 * kMs;
  }
  {  // A long stop first and a short one later: the longest counts.
    Run two = r;
    two.allowed = 1000 * kMs;
    const i64 from = 5'430 * kMs, to = 5'440 * kMs;
    for (u64 i = 0; i < two.heard_rows(); i++) change_row<Heard>(two.heard, i, [&](Heard& h) { if (h.when > from) h.when = std::max(h.when, to + 60 * kMs); });
    const Verdict w = judge(two);
    CHECK(w.word == Word::Kept && w.stops.size() == 2 && w.longest >= 249 * kMs && w.longest <= 251 * kMs && w.stopped_for > 310 * kMs);
  }
  {  // Many connections. Nobody hears anything for a second, and the first answer after it is to an order that is
     // only a moment old. The one that had waited is answered next.
    Day t;
    t.head.ticks = 100, t.head.last = 999 * kMs;
    t.lines = {{0, 0, 10, 1, 0, 0, 1, 1, Limit, 0}, {1 * kMs, 0, 10, 1, 0, 0, 1, 1, Limit, 0}, {999 * kMs, 0, 10, 1, 0, 0, 1, 2, Limit, 1}}, t.id = {0, 1, 2, 1};
    Run m = simple_run(t, {1, 3, 2}, {5'000 * kMs, 5'001 * kMs, 5'999 * kMs}, {5'000 * kMs + 1000, 6'000 * kMs + 1000, 6'000 * kMs});
    m.many = true, m.allowed = 100 * kMs;
    const Verdict w = judge(m);
    CHECK(is("a stop that ends with the answer to a new order", w, Word::Stopped, 8, "trading stopped for 999 ms"));
    CHECK(w.stops.size() == 1);
    // The same, dead from the first moment on.
    t.lines.push_back({999 * kMs, 0, 5, 1, 0, 0, 1, 3, Limit, 0}), t.id.push_back(1);
    m = simple_run(t, {}, {5'000 * kMs, 5'001 * kMs, 5'999 * kMs, 5'999 * kMs}, {6'000 * kMs + 1000, 6'000 * kMs + 1000, 6'000 * kMs + 1000, 6'000 * kMs});
    m.many = true, m.allowed = 100 * kMs;
    CHECK(is("dead from the start", judge(m), Word::Stopped, 8, "trading stopped for 1000 ms"));
  }
  CHECK(limit95(20) > 0.139 && limit95(20) < 0.1392 && limit95(1000) < 0.003 && limit95(0) == 1);
  printf("ok   a stop of 250 ms, seen from when orders were due\n");
  return 0;
}

int good_runs(u64 seed, Run& kept) {
  u64 kills = 0, runs = 0, reports = 0, repeats = 0, refused = 0, seen = 0, trades = 0;
  for (u64 s = seed; s < seed + 60; s++) {
    const bool many = s % 3 == 2;
    const Day d = make_day(300 + u32(s % 7) * 50, 4, 3 + u32(s % 5), s, Core{flux::Matcher(1000), {}, {}});
    Run r = Player(d, many, s).play(int(s % 6));
    r.two = s % 2, r.speed = 1;
    const Verdict v = judge(r);
    if (!is("a good run, seed " + text(s), v, Word::Kept, 0)) return 1;
    CHECK(v.sessions == 1 + s % 6 && v.faults.size() == s % 6 && v.in_log == d.lines.size() && v.expected == d.lines.size());
    CHECK(many || v.different == 0);
    kills += s % 6, runs++, reports += v.reports, repeats += v.repeats, refused += v.notices, seen += v.seen, trades += v.trades;
    if (!many && s % 6 >= 2 && r.two && kept.tape.empty()) kept = r;
    if (many) {
      r.many = false;
      if (!is("many connections judged as one", judge(r), Word::Broken, 1)) return 1;
    } else {
      // The same day without any kill: the same trades and the same books.
      Run calm = Player(d, false, s + 1000).play(0);
      calm.two = false, calm.same_as = v.fingerprint;
      if (!is("the same without kills", judge(calm), Word::Kept, 0)) return 1;
    }
  }
  CHECK(repeats && refused && trades && seen && !kept.tape.empty());
  printf("ok   %llu good runs of the real exchange code: %llu trades, %llu reports, %llu changes. Wrongly blamed: 0, so at most %s of runs like these (95%% limit)\n", (unsigned long long)runs,
         (unsigned long long)trades, (unsigned long long)reports, (unsigned long long)seen, percent(limit95(double(runs))).c_str());
  printf("     %llu kills in them, 0 broke a promise: at most %s for each kill (95%% limit)\n", (unsigned long long)kills, percent(limit95(double(kills))).c_str());
  return 0;
}

// The notes of one follower end near the start, and the other goes on for a long day. The
// judge forgets old changes on the way, and once looked for the first follower's among them.
int ends_early(u64 seed) {
  const Day d = make_day(3000, 3, 5, seed, Core{flux::Matcher(1000), {}, {}});
  Run r = Player(d, false, seed).play(0);
  r.speed = 1, r.seen[1] = r.seen[0], r.seen[0].resize(8 * sizeof(Seen));
  if (!is("a follower stops early, and the other goes on", judge(r), Word::Stopped, 5, "never got the last")) return 1;
  // And reports are forgotten too, once there were 4096 newer ones. A repeat of one that old proves nothing.
  const Day two = make_day(9000, 1, 2, seed, Core{flux::Matcher(1 << 14), {}, {}});
  Run late = simple_run(two);
  Heard h = row<Heard>(late.heard, 3);
  h.when = row<Heard>(late.heard, late.heard_rows() - 1).when, put(late.heard, h);
  if (!is("a report is repeated very late", judge(late), Word::NotKnown, 0, "repeated so late")) return 1;
  printf("ok   a long day: a follower whose notes end early, and a report that is repeated very late\n");
  return 0;
}

// Each command and what the judge's books say to it, in the layout that tests/reference_match.py reads.
void trace(u64 commands, u64 seed) {
  Random r(seed);
  PlainBook book({1u << 30, 400, 1u << 14});  // As much room as the Python version has.
  std::vector<Said> said;
  std::vector<u64> count(65536);
  struct Known {
    u16 trader, stock;
    u64 id;
  };
  std::vector<Known> known;
  for (u64 i = 0; i < commands; i++) {
    Logged c{i64(i), 0, 0, 1, u32(1000 + r.below(40)), u32(1 + r.below(50)), u16(1 + r.below(12)), u8(r.below(4)), u8(r.below(2)), 0, 0};
    u16 stock = u16(1 + r.below(8));
    if (!known.empty() && r.below(100) < 55) {
      const Known& k = known[r.one_in(8) ? r.below(known.size()) : known.size() - 1 - r.below(std::min<size_t>(known.size(), 400))];
      c.act = r.one_in(3) ? Cancel : Replace, c.target = k.id, c.trader = k.trader, stock = k.stock;
      if (r.one_in(50)) c.trader = u16(1 + r.below(12));
      if (r.one_in(50)) stock = u16(1 + r.below(8));
    }
    if (r.one_in(60)) c.price = r.one_in(2) ? 0 : u32(r.below(1ull << 32));
    if (r.one_in(60)) c.qty = r.one_in(2) ? 0 : u32(r.below(1ull << 32));
    if (r.one_in(200)) c.side = u8(r.below(256));
    if (r.one_in(200)) c.act = u8(r.below(256));
    if (r.one_in(200)) stock = u16(r.below(65536));
    if (r.one_in(300)) c.target = r.rnd();
    c.id = ++count[c.trader], c.stock = stock, c.magic = kLoggedMagic;
    said.clear();
    book.apply({c.id, c.target, c.price, c.qty, c.trader, stock, c.act, c.side, 0}, said);
    if (c.act <= Replace && c.act != Cancel) known.push_back({c.trader, stock, c.id});
    const u32 n = u32(said.size());
    std::string out;
    put(out, c), put(out, n);
    for (auto& s : said) {
      put(out, s.order), put(out, s.request), put(out, s.qty), put(out, s.price), put(out, s.open), put(out, s.trader);
      put(out, s.what), put(out, s.why), put(out, s.side), put(out, s.maker), put(out, s.stock);
    }
    fwrite(out.data(), 1, out.size(), stdout);
  }
}

// A run too large to hold twice: written straight to the disk, by the judge's own books, with one session.
void big(const std::string& dir, u32 lines) {
  Random r(1);
  std::filesystem::create_directories(dir + "/log");
  const auto open = [&](const std::string& name) {
    FILE* f = fopen((dir + "/" + name).c_str(), "wb");
    if (!f) throw std::runtime_error("can not write to " + dir);
    return f;
  };
  FILE *tape = open("tape"), *sent = open("sent"), *heard = open("heard"), *log = nullptr;
  const auto write = [](FILE* f, const auto& x) {
    if (fwrite(&x, sizeof x, 1, f) != 1) throw std::runtime_error("the disk is full");
  };
  TapeHead head{kTapeMagic, lines, 0, 0, 0, 0, From::MadeUp, 100, 0, 0};
  write(tape, head);
  PlainBook books;
  std::vector<Said> said;
  std::vector<u32> count(65536), ids(lines + 1);
  std::vector<u64> made(65536);
  std::vector<TapeLine> all;
  std::vector<u32> live;
  all.reserve(lines);
  u64 seq = 0, room = 0, file = 0;
  const auto add = [&](const Logged& c) {
    if (room < 200) {
      if (log) write(log, flux::kNextFile), fclose(log);
      log = open("log" + flux::log_path("", 'V', ++file)), room = 64 << 20;
    }
    flux::Rec rec{};
    rec.len = sizeof c, rec.kind = flux::Frame, rec.t = c.t, rec.seq = ++seq, rec.crc = flux::crc32(&c, sizeof c, flux::kSeed), rec.head = flux::head_crc(rec);
    write(log, rec), write(log, c), room -= 96;
  };
  add({1000, 0, 0, 0, 0, 0, 0, Begin, 0, 0, kLoggedMagic});
  for (u16 t = 1; t <= 240; t++) add({1000 + t, 0, 0, 7, 0, 0, t, Login, 0, 0, kLoggedMagic});
  u32 crc_so_far = 0;
  for (u32 n = 1; n <= lines; n++) {
    // About as in a recorded day: 45 in 100 are new, as many go, some are replaced, 3 trade. Some 8,000 stocks, the first ones busiest.
    TapeLine l{i64(n) * 1000, 0, 0, 0, 0, 0, 0, 0, OnlyWait, 0};
    const u64 what = r.below(100);
    l.stock = u16(1 + r.below(1 + r.below(8000))), l.side = u8(r.below(2)), l.trader = u16(1 + r.below(200));
    const u32 away = u32(r.below(1 + r.below(60)));
    l.price = l.side ? 10'001 + away : 10'000 - away, l.qty = u32(1 + r.below(300));
    if (what >= 97) l.act = TradeNow, l.trader = u16(201 + r.below(40)), l.price = l.side ? 9'000 : 11'000;
    else if (what >= 48 && !live.empty() && (live.size() > 50'000 || what >= 90)) {
      const size_t at = r.below(live.size());
      l.target = live[at], live[at] = live.back(), live.pop_back();
      const TapeLine& t = all[l.target - 1];
      l.act = what >= 90 ? Replace : Cancel, l.trader = t.trader, l.stock = t.stock, l.side = t.side;
      l.price = l.act == Cancel ? 0 : t.side ? 10'001 + away : 10'000 - away;
      if (l.act == Cancel) l.qty = 0;
    }
    if (l.act == OnlyWait || l.act == Replace) live.push_back(n);
    ids[n] = ++count[l.trader];
    all.push_back(l);
    write(tape, l), crc_so_far = flux::crc32(&l, sizeof l, crc_so_far);
    const Logged c{i64(10'000 + u64(n) * 1000), ids[n], l.target ? ids[l.target] : 0, 7, l.price, l.qty, l.trader, l.act, l.side, l.stock, kLoggedMagic};
    add(c), write(sent, i64(c.t - 500));
    said.clear();
    books.apply({c.id, c.target, c.price, c.qty, c.trader, l.stock, c.act, c.side, n}, said);
    for (auto& s : said)
      if (s.what != Level) {
        const u64 number = ++made[s.trader];
        write(heard, Heard{c.t + 300, {number, c.t, s.order, s.request, s.request ? 7 : 0, s.qty, 1000, number > 1 ? 1000 : 0, s.price, s.open, s.trader, s.stock, s.what, s.why, s.side, s.maker, kToldMagic}});
      }
  }
  write(log, u64(0));
  head.first = 1000, head.last = i64(lines) * 1000, head.crc = crc_so_far;
  fseek(tape, 0, SEEK_SET), write(tape, head);
  for (FILE* f : {tape, sent, heard, log}) fclose(f);
  printf("%u lines, %zu waiting at the end\n", lines, books.waiting());
}
}  // namespace

int main(int argc, char** argv) try {
  const std::vector<std::string> args(argv + 1, argv + argc);
  if (args.size() == 3 && args[0] == "trace") return trace(std::stoull(args[1]), std::stoull(args[2])), 0;
  if (args.size() == 3 && args[0] == "big") return big(args[1], u32(std::stoul(args[2]))), 0;
  const u64 times = args.empty() ? 10'000 : std::stoull(args[0]), seed = args.size() < 2 ? 1 : std::stoull(args[1]);
  Run good;
  if (by_hand() || good_runs(seed, good) || other_runs(seed) || stops() || ends_early(seed) || by_name(good) || at_random(good, times, seed)) return 1;
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "day_judge: %s\n", e.what());
  return 1;
}
