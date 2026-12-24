// Checks the matching core against a book so simple it is plainly right: one
// list of orders in order of arrival, searched from the start every time.
//
//   build/match [MILLIONS] [SEED]    compare them on random commands
//   build/match speed                time the real core alone
#include <algorithm>
#include <cstdlib>
#include <list>
#include <map>
#include <new>

#include "match.hpp"
#include "venue_net.hpp"
using namespace flux;

// Counts every allocation in the program, so "no allocation once warm" is
// checked and not just claimed.
static u64 allocations = 0;
void* operator new(size_t n) {
  allocations++;
  if (void* p = malloc(n)) return p;
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept { free(p); }
void operator delete(void* p, size_t) noexcept { free(p); }

#define CHECK(x) \
  do { \
    if (!(x)) fprintf(stderr, "%s:%d: %s (command %llu)\n", __FILE__, __LINE__, #x, (unsigned long long)step), exit(1); \
  } while (0)

namespace {
u64 step = 0;
struct Random {
  u64 s;
  u64 next() {
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return s;
  }
  u64 below(u64 n) { return (next() >> 11) % n; }
};

struct Simple {
  struct Order {
    u64 id;
    u16 trader;
    u8 side;
    u32 price, open, filled;
    bool post;
  };
  std::list<Order> all;  // Oldest first.
  size_t room;
  std::vector<Event> out;

  void level(u8 side, u32 price) {
    u64 qty = 0;
    u32 n = 0;
    for (auto& o : all)
      if (o.side == side && o.price == price) qty += o.open, n++;
    out.push_back({0, 0, qty, price, n, 0, What::LevelSet, Why::None, side, false});
  }
  void reject(const Command& c, Why why) { out.push_back({c.target, c.id, c.qty, c.price, 0, c.trader, What::Rejected, why, u8(c.side & 1), false}); }
  // The best price on the other side that this order may trade at. Oldest wins a tie.
  std::list<Order>::iterator match(u8 side, u32 limit) {
    auto found = all.end();
    for (auto i = all.begin(); i != all.end(); ++i) {
      if (i->side == side || (side ? i->price < limit : i->price > limit)) continue;
      if (found == all.end() || (side ? i->price > found->price : i->price < found->price)) found = i;
    }
    return found;
  }
  void run(Order in, u32 limit, bool rests) {
    u32 at = 0;  // The price being traded at, until it has been reported.
    Why stop = rests ? Why::None : Why::NoMoreToTrade;
    while (in.open) {
      auto m = match(in.side, limit);
      if (at && (m == all.end() || m->price != at)) level(in.side ^ 1, at), at = 0;
      if (m == all.end()) break;
      if (m->trader == in.trader) {
        stop = Why::OwnOrder;
        break;
      }
      u32 n = std::min(in.open, m->open);
      in.open -= n, in.filled += n, m->open -= n, m->filled += n;
      out.push_back({m->id, 0, n, m->price, m->open, m->trader, What::Traded, Why::None, m->side, true});
      out.push_back({in.id, 0, n, m->price, in.open, in.trader, What::Traded, Why::None, in.side, false});
      at = m->price;
      if (!m->open) all.erase(m);
    }
    if (at) level(in.side ^ 1, at);
    if (!in.open) return;
    if (stop != Why::None) {
      out.push_back({in.id, 0, in.open, in.price, 0, in.trader, What::Canceled, stop, in.side, false});
    } else {
      all.push_back(in);
      level(in.side, in.price);
    }
  }
  void apply(const Command& c) {
    out.clear();
    bool bad_price = c.price < 1 || c.price > kPrices - 1, bad_qty = c.qty < 1 || c.qty > kMaxQty;
    auto old = std::find_if(all.begin(), all.end(), [&](auto& o) { return o.trader == c.trader && o.id == c.target; });
    switch (c.act) {
      case Act::Limit:
      case Act::PostOnly:
      case Act::Ioc:
      case Act::Market: {
        bool rests = c.act == Act::Limit || c.act == Act::PostOnly, market = c.act == Act::Market;
        if (c.side > 1) return reject(c, Why::BadCommand);
        if (!market && bad_price) return reject(c, Why::BadPrice);
        if (bad_qty) return reject(c, Why::BadQty);
        if (rests && all.size() == room) return reject(c, Why::BookFull);
        if (c.act == Act::PostOnly && match(c.side, c.price) != all.end()) return reject(c, Why::WouldTrade);
        u32 price = market ? 0 : c.price;
        out.push_back({c.id, c.id, c.qty, price, c.qty, c.trader, What::Accepted, Why::None, c.side, false});
        return run({c.id, c.trader, c.side, price, c.qty, 0, c.act == Act::PostOnly}, market ? (c.side ? 0 : ~0u) : c.price, rests);
      }
      case Act::Cancel: {
        if (old == all.end()) return reject(c, Why::UnknownOrder);
        Order o = *old;
        all.erase(old);
        out.push_back({o.id, c.id, o.open, o.price, 0, o.trader, What::Canceled, Why::Asked, o.side, false});
        return level(o.side, o.price);
      }
      case Act::Replace: {
        if (old == all.end()) return reject(c, Why::UnknownOrder);
        if (bad_price) return reject(c, Why::BadPrice);
        if (bad_qty) return reject(c, Why::BadQty);
        Order o = *old;
        if (c.qty <= o.filled) {
          all.erase(old);
          out.push_back({o.id, c.id, o.open, o.price, 0, o.trader, What::Canceled, Why::AlreadyFilled, o.side, false});
          return level(o.side, o.price);
        }
        Order now = o;
        now.id = c.id, now.price = c.price, now.open = c.qty - o.filled;
        Event said{o.id, c.id, c.qty, c.price, now.open, o.trader, What::Replaced, Why::None, o.side, false};
        if (o.price == c.price && now.open <= o.open) {
          out.push_back(said);
          *old = now;
          if (now.open != o.open) level(o.side, o.price);
          return;
        }
        if (o.post && match(o.side, c.price) != all.end()) return reject(c, Why::WouldTrade);
        out.push_back(said);
        all.erase(old);
        level(o.side, o.price);
        return run(now, now.price, true);
      }
      default: return reject(c, Why::BadCommand);
    }
  }
};

// Random commands that mostly make sense, around a price that wanders. Some are
// nonsense on purpose. Ids of recent orders are kept so cancels usually hit.
struct Flow {
  Random rnd;
  u32 traders, width, spread_qty;
  bool nonsense;
  std::array<u64, kTraders> last{};
  std::array<std::pair<u16, u64>, 256> recent{};
  u32 middle = 100'000;
  Command next() {
    if (rnd.below(500) == 0) middle = 1000 + u32(rnd.below(rnd.below(50) ? 200 : kPrices - 2000));
    Command c{};
    c.trader = u16(1 + rnd.below(traders));
    c.side = u8(rnd.below(2));
    u64 roll = rnd.below(100);
    c.act = roll < 40 ? Act::Limit : roll < 50 ? Act::PostOnly : roll < 57 ? Act::Ioc : roll < 60 ? Act::Market : roll < 85 ? Act::Cancel : Act::Replace;
    c.price = middle + u32(rnd.below(width)) - (c.side ? width / 4 : width * 3 / 4);
    c.qty = 1 + u32(rnd.below(spread_qty));
    if (c.act >= Act::Cancel) {
      auto [who, id] = recent[rnd.below(recent.size())];
      if (who) c.trader = who, c.target = id;
      if (nonsense && rnd.below(50) == 0) c.trader = u16(1 + rnd.below(traders));                              // Someone else's order.
      if (nonsense && rnd.below(50) == 0) c.target |= u64(rnd.below(traders) ^ c.trader) << 48;                // Someone else's key.
    }
    if (nonsense && rnd.below(100) == 0) {
      switch (rnd.below(6)) {
        case 0: c.price = 0; break;
        case 1: c.price = kPrices + u32(rnd.below(3)) - 1; break;
        case 2: c.qty = 0; break;
        case 3: c.qty = kMaxQty + u32(rnd.below(2)); break;
        case 4: c.side = u8(rnd.below(256)); break;
        case 5: c.act = Act(rnd.below(256)); break;
      }
    }
    c.id = ++last[c.trader];
    if (c.act != Act::Cancel) recent[rnd.below(recent.size())] = {c.trader, c.id};
    return c;
  }
};

void compare(u64 commands, u64 seed, u32 room, u32 traders, u32 width) {
  Matcher real(room);
  Simple simple;
  simple.room = room;
  Flow flow{{seed * 2654435769 + 1}, traders, width, 100, true, {}, {}};
  std::vector<Event> out;
  // Everything ever asked for, and where it went: traded, canceled or waiting.
  std::map<std::pair<u16, u64>, std::array<u64, 4>> orders;  // asked, traded, canceled, renamed
  std::array<std::array<u64, 2>, 2> traded{};                 // [maker][side]
  u64 trades = 0, fullest = 0;
  for (u64 i = 0; i < commands; i++, step++) {
    Command c = flow.next();
    out.clear();
    real.apply(c, out);
    simple.apply(c);
    CHECK(out == simple.out);

    // Never crossed, and exactly one answer. Checked without the simple book.
    CHECK(!real.best(0) || !real.best(1) || real.best(0) < real.best(1));
    CHECK(std::count_if(out.begin(), out.end(), [&](auto& e) { return e.request == c.id; }) == 1);
    u16 last_maker = 0;
    for (auto& e : out) {
      auto& o = orders[{e.trader, e.order}];
      if (e.what == What::Accepted) o[0] = e.qty;
      if (e.what == What::Traded) {
        o[1] += e.qty, traded[e.maker][e.side] += e.qty, trades++;
        CHECK(e.maker || e.trader != last_maker);  // Nobody trades with themself.
        if (e.maker) last_maker = e.trader;
        CHECK(e.qty && o[0] - o[1] == e.open);
      }
      if (e.what == What::Canceled) o[2] += e.qty;
      if (e.what == What::Replaced) {
        auto& after = orders[{e.trader, e.request}];
        after = {e.qty, o[1], 0, 0};
        orders.erase({e.trader, e.order});
      } else if (e.what != What::LevelSet && e.what != What::Rejected && e.open == 0 && e.what != What::Accepted && o[0] == o[1] + o[2]) {
        orders.erase({e.trader, e.order});  // Fully accounted for. An early or double end fails below.
      }
      if (e.what == What::LevelSet || e.what == What::Rejected) {
        if (auto x = orders.find({e.trader, e.order}); x != orders.end() && x->second[0] == 0) orders.erase(x);
      }
    }
    CHECK(traded[0][0] == traded[1][1] && traded[0][1] == traded[1][0]);  // Bought equals sold.
    fullest = std::max<u64>(fullest, real.resting());
    if (i % 4096 == 0 || i + 1 == commands) {
      // What is still owed is exactly what is waiting, order by order and in order.
      std::vector<std::array<u64, 6>> a, b;
      real.each_order([&](u8 s, u32 p, u16 t, u64 id, u32 open, u32 filled) { a.push_back({s, p, t, id, open, filled}); });
      for (auto& o : simple.all) b.push_back({o.side, o.price, o.trader, o.id, o.open, o.filled});
      std::stable_sort(b.begin(), b.end(), [](auto& x, auto& y) { return std::pair(x[0], x[1]) < std::pair(y[0], y[1]); });
      CHECK(a == b && a.size() == real.resting() && a.size() == orders.size());
      for (auto& o : a) {
        auto& book = orders[{u16(o[2]), o[3]}];
        CHECK(book[0] == book[1] + book[2] + o[4] && book[1] == o[5]);
      }
    }
  }
  printf("ok   %llu commands, %llu trades, up to %llu orders of %u, %u traders, seed %llu\n", (unsigned long long)commands,
         (unsigned long long)trades / 2, (unsigned long long)fullest, room, traders, (unsigned long long)seed);
}

void by_hand() {
  Matcher m(16);
  std::vector<Event> e;
  auto go = [&](Act act, u16 who, u64 id, u8 side, u32 price, u32 qty, u64 target = 0) {
    e.clear();
    m.apply({0, id, target, price, qty, who, act, side, 0}, e);
  };
  go(Act::Limit, 1, 1, 1, 101, 5);   // First at 101.
  go(Act::Limit, 2, 1, 1, 101, 5);   // Second at 101.
  go(Act::Limit, 2, 2, 1, 100, 5);   // Later, but a better price.
  go(Act::Limit, 3, 1, 0, 101, 7);   // Takes all of 100, then 2 from the older order at 101.
  CHECK(e.size() == 7 && e[1].trader == 2 && e[1].price == 100 && e[1].qty == 5 && e[4].trader == 1 && e[4].qty == 2);
  go(Act::Replace, 1, 2, 1, 101, 4, 1);  // 4 in all, 2 already traded: 2 left, and still first.
  CHECK(e[0].what == What::Replaced && e[0].open == 2);
  go(Act::Ioc, 3, 2, 0, 101, 1);
  CHECK(e[1].trader == 1 && e[1].order == 2 && e[1].open == 1);
  go(Act::Replace, 1, 3, 1, 101, 9, 2);  // Asking for more goes to the back.
  go(Act::Ioc, 3, 3, 0, 101, 1);
  CHECK(e[1].trader == 2);
  go(Act::PostOnly, 3, 4, 0, 101, 1);
  CHECK(e.size() == 1 && e[0].why == Why::WouldTrade);
  go(Act::Market, 1, 4, 0, 0, 100);  // Takes the 4 ahead, then meets its own order.
  CHECK(e.back().why == Why::OwnOrder && e.back().qty == 96 && m.resting() == 1 && m.best(1) == 101);
  go(Act::Market, 3, 5, 0, 0, 100);
  CHECK(e.back().why == Why::NoMoreToTrade && e.back().qty == 94 && m.resting() == 0);
  printf("ok   by hand\n");
}

void speed() {
  for (auto [depth, width] : {std::pair{10'000u, 200u}, std::pair{500'000u, 20'000u}}) {
    Matcher m;
    // Fill the book first, away from the middle, so it has a realistic size.
    Random rnd{99};
    std::vector<Event> out;
    out.reserve(1 << 16);
    std::array<u64, kTraders> id{};
    for (u32 i = 0; i < depth; i++) {
      u8 side = u8(i & 1);
      u32 away = u32(rnd.below(width));
      m.apply({0, ++id[200], 0, side ? 100'101 + away : 99'999 - away, 1 + u32(rnd.below(100)), 200, Act::Limit, side, 0}, out);
      out.clear();
    }
    Flow flow{{7}, 100, 200, 100, false, {}, {}};
    constexpr size_t kCount = 4'000'000;
    std::vector<Command> commands(kCount);
    for (auto& c : commands) {
      c = flow.next();
      c.price = 99'950 + c.price % 200;  // Stay near the middle.
    }
    u64 events = 0, before = 0;
    auto run = [&](size_t from, size_t to) {
      for (size_t i = from; i < to; i++) {
        out.clear();
        m.apply(commands[i], out);
        events += out.size();
      }
    };
    run(0, kCount / 4);  // Warm up.
    before = allocations;
    events = 0;
    i64 t = fine_ns();
    run(kCount / 4, kCount * 3 / 4);
    double seconds = double(fine_ns() - t) / 1e9;
    u64 made = events, asked = allocations - before;
    Histogram each;
    for (size_t i = kCount * 3 / 4; i < kCount; i++) {
      i64 a = fine_ns();
      out.clear();
      m.apply(commands[i], out);
      each.add(fine_ns() - a);
    }
    printf("{\"resting\":%zu,\"commands_per_second\":%.0f,\"ns_each\":%.1f,\"events_per_command\":%.2f,\"allocations\":%llu,\"one_command_ns\":%s}\n",
           m.resting(), kCount / 2 / seconds, seconds * 1e9 / (kCount / 2), double(made) / (kCount / 2), (unsigned long long)asked, each.json().c_str());
    CHECK(asked == 0);
  }
}
}  // namespace

int main(int argc, char** argv) {
  if (argc > 1 && std::string(argv[1]) == "speed") return speed(), 0;
  u64 millions = argc > 1 ? strtoull(argv[1], nullptr, 10) : 4, seed = argc > 2 ? strtoull(argv[2], nullptr, 10) : 1;
  by_hand();
  compare(millions * 500'000, seed, 1024, 8, 24);          // Busy and tight, few traders: many own-order meetings.
  compare(millions * 300'000, seed + 1, 24, 40, 60);       // A book that is often full.
  compare(millions * 200'000, seed + 2, 1024, 200, 3000);  // Wide: prices far apart, across the bit levels.
  return 0;
}
