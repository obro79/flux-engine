// Checks the matching core against a book so simple it is plainly right: one
// list of the orders of all stocks in order of arrival, searched from the start
// every time.
//
//   build/match [MILLIONS] [SEED]    compare them on random commands
//   build/match speed                time the real core alone, on one stock
//   build/match trace N SEED         commands and events, for tests/reference_match.py
#include <algorithm>
#include <cstdlib>
#include <list>
#include <map>
#include <new>

#include "match.hpp"
#include "memory.hpp"
#include "venue_net.hpp"
using namespace flux;

// Counts every allocation in the program, so "no allocation once warm" is
// checked and not just claimed.
static u64 allocations = 0;
// Not inline: gcc 13 sees only one half of a pair then, and warns that the other half does not fit.
[[gnu::noinline]] void* operator new(size_t n) {
  allocations++;
  if (void* p = malloc(n)) return p;
  throw std::bad_alloc();
}
void* operator new(size_t n, const std::nothrow_t&) noexcept { return allocations++, malloc(n); }  // std::stable_sort on Linux.
// Not inline, or gcc sees a free() for a new and thinks it is a mistake.
[[gnu::noinline]] void operator delete(void* p) noexcept { free(p); }
[[gnu::noinline]] void operator delete(void* p, size_t) noexcept { free(p); }

#define CHECK(x) \
  do { \
    if (!(x)) fprintf(stderr, "%s:%d: %s (command %llu)\n", __FILE__, __LINE__, #x, (unsigned long long)step), exit(1); \
  } while (0)

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define WATCHED
#endif
#endif
#if defined(WATCHED) || defined(__SANITIZE_ADDRESS__)
constexpr bool kWatched = true;
#else
constexpr bool kWatched = false;
#endif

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
    u16 trader, stock;
    u8 side;
    u32 price, open, filled;
    bool post;
  };
  std::list<Order> all;  // Oldest first.
  size_t room;
  std::vector<Event> out;

  void level(u16 stock, u8 side, u32 price) {
    u64 qty = 0;
    u32 n = 0;
    for (auto& o : all)
      if (o.stock == stock && o.side == side && o.price == price) qty += o.open, n++;
    out.push_back({0, 0, qty, price, n, 0, What::LevelSet, Why::None, side, false, stock});
  }
  void reject(const Command& c, Why why) { out.push_back({c.target, c.id, c.qty, c.price, 0, c.trader, What::Rejected, why, u8(c.side & 1), false, c.stock}); }
  // The best price on the other side that this order may trade at. Oldest wins a tie.
  std::list<Order>::iterator match(u16 stock, u8 side, u32 limit) {
    auto found = all.end();
    for (auto i = all.begin(); i != all.end(); ++i) {
      if (i->stock != stock || i->side == side || (side ? i->price < limit : i->price > limit)) continue;
      if (found == all.end() || (side ? i->price > found->price : i->price < found->price)) found = i;
    }
    return found;
  }
  void run(Order in, u32 limit, bool rests) {
    u32 at = 0, trades = 0;  // `at`: the price being traded at, until it has been reported.
    Why stop = rests ? Why::None : Why::NoMoreToTrade;
    while (in.open) {
      auto m = match(in.stock, in.side, limit);
      if (at && (m == all.end() || m->price != at)) level(in.stock, in.side ^ 1, at), at = 0;
      if (m == all.end()) break;
      if (m->trader == in.trader) {
        stop = Why::OwnOrder;
        break;
      }
      if (trades++ == kMaxTrades) {
        stop = Why::TooManyTrades;
        break;
      }
      u32 n = std::min(in.open, m->open);
      in.open -= n, in.filled += n, m->open -= n, m->filled += n;
      out.push_back({m->id, 0, n, m->price, m->open, m->trader, What::Traded, Why::None, m->side, true, in.stock});
      out.push_back({in.id, 0, n, m->price, in.open, in.trader, What::Traded, Why::None, in.side, false, in.stock});
      at = m->price;
      if (!m->open) all.erase(m);
    }
    if (at) level(in.stock, in.side ^ 1, at);
    if (!in.open) return;
    if (stop != Why::None) {
      out.push_back({in.id, 0, in.open, in.price, 0, in.trader, What::Canceled, stop, in.side, false, in.stock});
    } else {
      all.push_back(in);
      level(in.stock, in.side, in.price);
    }
  }
  void apply(const Command& c) {
    out.clear();
    if (c.act > Act::Replace) return reject(c, Why::BadCommand);
    if (c.stock < 1 || c.stock > kStocks - 1) return reject(c, Why::UnknownStock);
    bool bad_price = c.price < 1 || c.price > kPrices - 1, bad_qty = c.qty < 1 || c.qty > kMaxQty;
    auto old = std::find_if(all.begin(), all.end(), [&](auto& o) { return o.trader == c.trader && o.id == c.target; });
    if (c.act >= Act::Cancel && old != all.end() && old->stock != c.stock) {
      reject(c, Why::OtherStock);
      return void(out.back().stock = old->stock);
    }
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
        if (c.act == Act::PostOnly && match(c.stock, c.side, c.price) != all.end()) return reject(c, Why::WouldTrade);
        u32 price = market ? 0 : c.price;
        out.push_back({c.id, c.id, c.qty, price, c.qty, c.trader, What::Accepted, Why::None, c.side, false, c.stock});
        return run({c.id, c.trader, c.stock, c.side, price, c.qty, 0, c.act == Act::PostOnly}, market ? (c.side ? 0 : ~0u) : c.price, rests);
      }
      case Act::Cancel: {
        if (old == all.end()) return reject(c, Why::UnknownOrder);
        Order o = *old;
        all.erase(old);
        out.push_back({o.id, c.id, o.open, o.price, 0, o.trader, What::Canceled, Why::Asked, o.side, false, o.stock});
        return level(o.stock, o.side, o.price);
      }
      case Act::Replace: {
        if (old == all.end()) return reject(c, Why::UnknownOrder);
        if (bad_price) return reject(c, Why::BadPrice);
        if (bad_qty) return reject(c, Why::BadQty);
        Order o = *old;
        if (c.qty <= o.filled) {
          all.erase(old);
          out.push_back({o.id, c.id, o.open, o.price, 0, o.trader, What::Canceled, Why::AlreadyFilled, o.side, false, o.stock});
          return level(o.stock, o.side, o.price);
        }
        Order now = o;
        now.id = c.id, now.price = c.price, now.open = c.qty - o.filled;
        Event said{o.id, c.id, c.qty, c.price, now.open, o.trader, What::Replaced, Why::None, o.side, false, o.stock};
        if (o.price == c.price && now.open <= o.open) {
          out.push_back(said);
          *old = now;
          if (now.open != o.open) level(o.stock, o.side, o.price);
          return;
        }
        if (o.post && match(o.stock, o.side, c.price) != all.end()) return reject(c, Why::WouldTrade);
        out.push_back(said);
        all.erase(old);
        level(o.stock, o.side, o.price);
        return run(now, now.price, true);
      }
      default: return;
    }
  }
};

// Random commands that mostly make sense, around a price that wanders in each stock.
// Some are nonsense on purpose. Recent orders are kept so cancels usually hit.
struct Flow {
  Random rnd;
  u32 traders, width, spread_qty;
  bool nonsense;
  u16 stocks = 1;
  bool far = false;  // Many prices lie anywhere at all.
  std::array<u64, kTraders> last{};
  struct Recent {
    u16 trader, stock;
    u64 id;
  };
  std::array<Recent, 256> recent{};
  std::array<u32, 64> middle{};  // Stocks that are 64 apart share one.
  // From the first to the last there is. A few of them get half of all commands.
  u16 stock() { return u16(1 + rnd.below(rnd.below(2) ? std::min<u16>(stocks, 5) : stocks) * ((kStocks - 2) / std::max(1, stocks - 1))); }
  Command next() {
    Command c{};
    c.stock = stock();
    u32& mid = middle[c.stock % 64];
    if (!mid) mid = 100'000;
    if (rnd.below(500) == 0) mid = 1000 + u32(rnd.below(rnd.below(50) ? 200 : kPrices - 2000));
    c.trader = u16(1 + rnd.below(traders));
    c.side = u8(rnd.below(2));
    u64 roll = rnd.below(100);
    c.act = roll < 40 ? Act::Limit : roll < 50 ? Act::PostOnly : roll < 57 ? Act::Ioc : roll < 60 ? Act::Market : roll < 85 ? Act::Cancel : Act::Replace;
    i64 away = i64(rnd.below(far && rnd.below(3) ? u64(1) << rnd.below(30) : width));
    away -= width / 4;
    c.price = u32(std::clamp<i64>(c.side ? mid + away : mid - away - 1, 1, kPrices - 1));
    c.qty = 1 + u32(rnd.below(spread_qty));
    if (c.act >= Act::Cancel) {
      auto [who, which, id] = recent[rnd.below(recent.size())];
      if (who) c.trader = who, c.stock = which, c.target = id;
      if (nonsense && rnd.below(50) == 0) c.trader = u16(1 + rnd.below(traders));                // Someone else's order.
      if (nonsense && rnd.below(50) == 0) c.target |= u64(rnd.below(traders) ^ c.trader) << 48;  // Someone else's key.
      if (nonsense && rnd.below(50) == 0) c.stock = stock();                                     // An order for another stock.
    }
    if (nonsense && rnd.below(100) == 0) {
      switch (rnd.below(7)) {
        case 0: c.price = 0; break;
        case 1: c.price = rnd.below(4) ? kPrices + u32(rnd.below(3)) - 1 : ~0u - u32(rnd.below(2)); break;
        case 2: c.qty = 0; break;
        case 3: c.qty = kMaxQty + u32(rnd.below(2)); break;
        case 4: c.side = u8(rnd.below(256)); break;
        case 5: c.act = Act(rnd.below(256)); break;
        case 6: c.stock = u16(std::array<u32, 4>{0, kStocks, u32(kStocks + c.stock), 65'535}[rnd.below(4)]); break;
      }
    }
    c.id = ++last[c.trader];
    if (c.act != Act::Cancel) recent[rnd.below(recent.size())] = {c.trader, c.stock, c.id};
    return c;
  }
};

void compare(u64 commands, u64 seed, u32 room, u32 traders, u32 width, u16 stocks = 1, bool far = false) {
  Matcher real(room);
  Simple simple;
  simple.room = room;
  Flow flow{{seed * 2654435769 + 1}, traders, width, 100, true, stocks, far};
  std::vector<Event> out;
  std::map<std::array<u32, 3>, std::pair<u64, u32>> told;  // Stock, side, price: what the changes add up to for a follower.
  // Everything ever asked for, and where it went: traded, canceled or waiting.
  std::map<std::pair<u16, u64>, std::array<u64, 4>> orders;  // asked, traded, canceled, renamed
  std::array<std::array<u64, 2>, 2> traded{};                 // [maker][side]
  u64 trades = 0, fullest = 0, most_pages = 0;
  for (u64 i = 0; i < commands; i++, step++) {
    Command c = flow.next();
    out.clear();
    real.apply(c, out);
    simple.apply(c);
    CHECK(out == simple.out);

    // Never crossed, and exactly one answer. Checked without the simple book.
    if (c.stock && c.stock < kStocks) CHECK(!real.best(c.stock, 0) || !real.best(c.stock, 1) || real.best(c.stock, 0) < real.best(c.stock, 1));
    CHECK(real.pages() < real.levels() || !real.levels());
    CHECK(std::count_if(out.begin(), out.end(), [&](auto& e) { return e.request == c.id; }) == 1);
    u16 last_maker = 0;
    for (auto& e : out) {
      CHECK(e.stock == c.stock || (e.what == What::Rejected && e.why == Why::OtherStock));  // No command touches another stock.
      if (e.what == What::LevelSet) {
        if (e.qty) told[{e.stock, e.side, e.price}] = {e.qty, e.open};
        else CHECK(told.erase({e.stock, e.side, e.price}) == 1);  // Never twice, or for a price nobody was at.
      }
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
    fullest = std::max<u64>(fullest, real.resting()), most_pages = std::max<u64>(most_pages, real.pages());
    if (i % 4096 == 0 || i + 1 == commands) {
      // What is still owed is exactly what is waiting, order by order and in order.
      std::vector<std::array<u64, 7>> a, b;
      std::map<std::array<u32, 3>, std::pair<u64, u32>> levels;
      for (u16 stock = 1; stock < kStocks; stock++) {
        real.each_order(stock, [&](u8 s, u32 p, u16 t, u64 id, u32 open, u32 filled) { a.push_back({s, p, t, id, open, filled, stock}); });
        real.each_level(stock, [&](u8 s, u32 p, u64 qty, u32 n) { levels[{stock, s, p}] = {qty, n}; });
      }
      CHECK(levels == told && levels.size() == real.levels());
      for (auto& o : simple.all) b.push_back({o.side, o.price, o.trader, o.id, o.open, o.filled, o.stock});
      std::stable_sort(b.begin(), b.end(), [](auto& x, auto& y) { return std::tuple(x[6], x[0], x[1]) < std::tuple(y[6], y[0], y[1]); });
      CHECK(a == b && a.size() == real.resting() && a.size() == orders.size());
      for (auto& o : a) {
        auto& book = orders[{u16(o[2]), o[3]}];
        CHECK(book[0] == book[1] + book[2] + o[4] && book[1] == o[5]);
      }
    }
  }
  printf("ok   %llu commands, %u stocks, %llu trades, up to %llu orders of %u and %llu pages, %u traders, seed %llu\n", (unsigned long long)commands, stocks,
         (unsigned long long)trades / 2, (unsigned long long)fullest, room, (unsigned long long)most_pages, traders, (unsigned long long)seed);
}

void by_hand() {
  Matcher m(16);
  std::vector<Event> e;
  u16 stock = 7;
  auto go = [&](Act act, u16 who, u64 id, u8 side, u32 price, u32 qty, u64 target = 0) {
    e.clear();
    m.apply({0, id, target, 0, price, qty, who, act, side, stock, kCommandMagic}, e);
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
  CHECK(e.back().why == Why::OwnOrder && e.back().qty == 96 && m.resting() == 1 && m.best(7, 1) == 101);
  go(Act::Market, 3, 5, 0, 0, 100);
  CHECK(e.back().why == Why::NoMoreToTrade && e.back().qty == 94 && m.resting() == 0);

  // Two stocks at one price. Neither sees the other.
  go(Act::Limit, 1, 5, 1, 50, 5);
  stock = kStocks - 1;
  go(Act::Limit, 1, 6, 1, 50, 8);
  go(Act::Limit, 2, 3, 0, 60, 6);  // More than waits in stock 7.
  CHECK(e.size() == 4 && e[1].trader == 1 && e[1].order == 6 && e[1].stock == stock && m.best(7, 1) == 50 && m.best(stock, 0) == 0);
  for (Act act : {Act::Cancel, Act::Replace}) {
    go(act, 1, 7, 1, 50, 1, 5);  // That order is for stock 7.
    CHECK(e.size() == 1 && e[0].what == What::Rejected && e[0].why == Why::OtherStock && e[0].stock == 7 && m.resting() == 2);
    go(act, 2, 4, 1, 50, 1, 5);  // And it is not this trader's. That is all he hears.
    CHECK(e.size() == 1 && e[0].why == Why::UnknownOrder && e[0].stock == stock && m.resting() == 2);
  }
  for (u16 wrong : {u16(0), kStocks, u16(65'535)})
    for (u8 act = 0; act <= u8(Act::Replace); act++) {
      stock = wrong;
      go(Act(act), 1, 8, 1, 50, 1, 5);
      CHECK(e.size() == 1 && e[0].what == What::Rejected && e[0].why == Why::UnknownStock && e[0].stock == wrong && e[0].request == 8 && m.resting() == 2);
    }

  // A command as it was before there were stocks, and one of today read by an old program.
  Command c{};
  const u32 old = 0x31444d43;
  memcpy(&c.stock, &old, sizeof old);
  CHECK(c.magic != kCommandMagic);
  u32 seen;
  for (u32 n = 0; n < 65'536; n++) {
    c.stock = u16(n), c.magic = kCommandMagic;
    memcpy(&seen, &c.stock, sizeof seen);
    CHECK(seen != old);
  }
  printf("ok   by hand\n");
}

// One order against more waiting orders than it may trade with. Both books must
// stop at the same place, whatever kind of order it is.
void huge_orders(u64 seed) {
  Matcher real(4096);
  Simple simple;
  simple.room = 4096;
  Random rnd{seed * 2654435769 + 1};
  std::vector<Event> out;
  std::array<u64, 3> id{};
  u64 capped = 0;
  auto go = [&](u16 who, Act act, u8 side, u32 price, u32 qty, u64 target = 0) {
    out.clear();
    Command c{0, ++id[who], target, 0, price, qty, who, act, side, 9, kCommandMagic};
    real.apply(c, out), simple.apply(c), step++;
    CHECK(out == simple.out);
    u64 trades = u64(std::count_if(out.begin(), out.end(), [](auto& e) { return e.what == What::Traded && e.maker; }));
    CHECK(trades <= kMaxTrades && out.size() <= 3 * kMaxTrades + 10);  // What bounds the time one command can take.
    if (out.back().why != Why::TooManyTrades) return;
    CHECK(trades == kMaxTrades && out.back().qty == qty - kMaxTrades);
    capped++;
  };
  for (int round = 0; round < 40; round++) {
    u8 side = u8(rnd.below(2));
    auto price = [&](u64 away) { return u32(side ? 1000 + away : 1000 - away); };
    while (real.resting() < 1500) go(1, Act::Limit, side, price(rnd.below(round % 2 ? 3 : 900)), 1);
    u32 qty = u32(900 + rnd.below(400));
    switch (round % 4) {
      case 0: go(2, Act::Market, side ^ 1, 0, qty); break;
      case 1: go(2, Act::Limit, side ^ 1, price(900), qty); break;
      case 2: go(2, Act::Ioc, side ^ 1, price(900), qty); break;
      case 3:  // A waiting order that is moved to where it trades.
        go(2, Act::Limit, side ^ 1, price(0) + (side ? -1u : 1u), qty);
        go(2, Act::Replace, side ^ 1, price(900), qty, id[2]);
    }
    while (real.best(9, 0) || real.best(9, 1)) go(2, Act::Market, side ^ 1, 0, kMaxTrades);
  }
  // One's own order comes right after the last trade allowed. That it is there is the reason given.
  for (u32 i = 0; i < kMaxTrades; i++) go(1, Act::Limit, 1, 1000, 1);
  go(2, Act::Limit, 1, 1000, 1);
  go(2, Act::Market, 0, 0, kMaxTrades + 1);
  CHECK(out.back().why == Why::OwnOrder);
  for (int i = 0; i < 5; i++) go(1, Act::Limit, 1, 2000, kMaxQty);  // At one price, more than 32 bits can count.
  CHECK(capped > 10);
  printf("ok   %llu orders were too big for one command\n", (unsigned long long)capped);
}

// Mostly new orders and cancels, as on real markets, where few orders ever trade. Of
// 100 commands about 49 add an order that waits, 49 cancel one and 2 take what is
// there. As many come as go, so the book keeps its size. Any waiting order is as
// likely to be canceled as any other, which is hard on the processor's cache.
struct Quoting {
  Random rnd;
  u32 width;
  std::vector<Command> waiting;  // Some have traded meanwhile. Canceling those is refused.
  std::array<u64, kTraders> last{};
  static u32 price(u8 side, u32 away) { return side ? 100'101 + away : 99'999 - away; }
  Command next() {
    Command c{};
    const u64 roll = rnd.below(100);
    c.act = roll < 2 ? Act::Market : roll < 51 ? Act::Limit : Act::Cancel;
    c.trader = u16(1 + rnd.below(100)), c.side = u8(rnd.below(2)), c.stock = 1;
    c.price = price(c.side, u32(rnd.below(width))), c.qty = 1 + u32(rnd.below(100));
    if (c.act == Act::Cancel) {
      std::swap(waiting[rnd.below(waiting.size())], waiting.back());
      c.trader = waiting.back().trader, c.target = waiting.back().id;
      waiting.pop_back();
    }
    c.id = ++last[c.trader];
    if (c.act == Act::Limit) waiting.push_back(c);
    return c;
  }
};

// A trader picks ids that would all be in one chain if no secret were mixed in, or, close
// together, only a small one. Looking for one more must not walk past all of them.
void chosen_ids(int apart) {
  Orders orders(1 << 16);  // As many chains.
  u64 back = 1;
  while (back * 0x9E3779B97F4A7C15u != 1) back *= 2 - back * 0x9E3779B97F4A7C15u;  // Undoes the first step.
  auto key = [&](u64 n) { return (n ^ n >> 32) * back; };                          // The first step makes n of it.
  for (u64 n = 1; n <= 30'000; n++) orders.insert(key(n << apart));  // Below 2^48 after the secret, all are in chain 0. Times 1 they are, and close ones also times 2^32.
  i64 best = 1'000'000'000;
  for (int i = 0; i < 100; i++) {
    const i64 before = now_ns();
    CHECK(orders.find(key(30'001ull << apart)) == 0);
    best = std::min(best, now_ns() - before);
  }
  CHECK(best < 3'000);  // Walking past 30,000 takes several times as long.
  printf("ok   chosen ids do not slow a search\n");
}

// What a hostile trader can do to memory: fill the exchange, each order at a price of
// its own, and prices that need as many pages as can be. Then all of it is canceled.
void full_house() {
  const i64 before = memory_used();
  Matcher m;
  std::vector<Event> out;
  out.reserve(16);
  const i64 empty = memory_used() - before;
  const u64 allocated = allocations;
  const u32 sides = 2 * (kStocks - 1);
  auto order = [&](Act act, u32 n) {
    // 128 prices on each side of each stock, and at each of seven steps only two ways to go.
    // A few of them have one more.
    const u32 k = n / sides;
    u32 price = 1u << 28 | (k >> 7) << 25;
    for (u32 bit = 0; bit < 7; bit++) price |= (k >> bit & 1) << 4 * bit;
    Command c{0, u64(n) + 1, 0, 0, price, 1, u16(1 + n % 255), act, u8(n % 2), u16(1 + n % sides / 2), kCommandMagic};
    if (c.side) c.price += 1u << 28;  // Sellers ask for more than anyone pays.
    if (act == Act::Cancel) c.id += kMaxOrders, c.target = n + 1;
    out.clear();
    m.apply(c, out);
    CHECK(out.size() == 2 && out[0].what == (act == Act::Cancel ? What::Canceled : What::Accepted) && out[1].what == What::LevelSet);
  };
  for (u32 n = 0; n < kMaxOrders; n++, step++) order(Act::Limit, n);
  const size_t pages = m.pages();
  const i64 full = memory_used() - before;
  CHECK(m.resting() == kMaxOrders && m.levels() == kMaxOrders && pages < m.levels() && pages > kMaxOrders / 64 * 63);
  out.clear();
  m.apply({0, 1u << 30, 0, 0, 5, 1, 1, Act::Limit, 0, 77, kCommandMagic}, out);
  CHECK(out.size() == 1 && out[0].why == Why::BookFull);
  for (u32 n = 0; n < kMaxOrders; n++, step++) order(Act::Cancel, n);
  CHECK(m.resting() == 0 && m.levels() == 0 && m.pages() == 0);
  for (u32 n = 0; n < kMaxOrders; n += 7, step++) order(Act::Limit, n);  // What was given back is used again.
  CHECK(allocations == allocated);
  const i64 after = memory_used() - before;
  printf("ok   %u orders, each at a price of its own and as awkward as can be: %zu pages, %lld MB, or %lld bytes each. Empty: %lld MB. In the end: %lld MB\n", kMaxOrders, pages,
         (long long)full >> 20, (long long)full / kMaxOrders, (long long)empty >> 20, (long long)after >> 20);
  // What is given back is noted in three lists of 4 bytes each. Nothing else may have grown.
  // An address sanitizer keeps notes of its own about all memory, so there it is not measured.
  if (!kWatched) CHECK(after < full + i64(kMaxOrders) * 13 && after < i64(kMaxOrders) * 152 && empty < i64(32) << 20);
}

// The prices of all stocks in pieces, each from where the last one ended. A repair
// service does it like that. And find() at each of them and right beside it.
void in_pieces(u64 seed) {
  Matcher m(3000);
  Flow flow{{seed * 2654435769 + 1}, 20, 60, 100, true, 40, true};
  std::vector<Event> out;
  using One = std::tuple<u16, u8, u32, u64, u32>;
  size_t most = 0;
  for (int round = 0; round < 200; round++) {
    for (int i = 0; i < 300; i++) out.clear(), m.apply(flow.next(), out);
    std::vector<One> all, pieces;
    for (u16 stock = 1; stock < kStocks; stock++) m.each_level(stock, [&](u8 side, u32 price, u64 qty, u32 n) { all.emplace_back(stock, side, price, qty, n); });
    const size_t piece = 1 + flow.rnd.below(50);
    for (u64 from = 0;;) {
      size_t n = 0;
      m.each_level_from(from, [&](u16 stock, u8 side, u32 price, u64 qty, u32 orders) {
        if (n == piece) return false;
        pieces.emplace_back(stock, side, price, qty, orders), n++;
        from = Matcher::spot(stock, side, price) + 1;
        return true;
      });
      if (n < piece) break;
    }
    CHECK(all == pieces && all.size() == m.levels());
    // And from anywhere at all, also far from every price.
    const u64 from = flow.rnd.below(2) ? flow.rnd.below(u64(kStocks) << 32) : Matcher::spot(flow.stock(), u8(flow.rnd.below(2)), u32(flow.rnd.below(kPrices)));
    size_t left = 0, want = size_t(std::count_if(all.begin(), all.end(), [&](auto& x) { return Matcher::spot(std::get<0>(x), std::get<1>(x), std::get<2>(x)) >= from; }));
    m.each_level_from(from, [&](auto...) { return ++left; });
    CHECK(left == want);
    most = std::max(most, all.size());
  }
  CHECK(most > 500);

  Prices prices(1000);
  u32 root = 0;
  std::map<u32, u32> there;
  for (int i = 0; i < 100'000; i++, step++) {
    const u32 price = u32(1 + flow.rnd.below(u64(1) << (1 + flow.rnd.below(29))));
    if (there.contains(price)) prices.erase(root, price), there.erase(price);
    else if (!prices.full()) there[price] = prices.insert(root, 1, 0, price);
    for (u32 near : {price - 1, price, price + 1, price ^ 1u << flow.rnd.below(30)}) CHECK(prices.find(root, near) == (there.contains(near) ? there[near] : 0));
  }
  CHECK(prices.levels() == there.size() && there.size() > 300);
  printf("ok   prices in pieces, and found one by one\n");
}

// A copy goes on the same and has as much room. Then neither knows of the other.
void copied(u64 seed) {
  Matcher one(2000);
  Flow flow{{seed * 2654435769 + 1}, 20, 60, 100, true, 40, true};
  std::vector<Event> a, b;
  while (one.resting() < 200) a.clear(), one.apply(flow.next(), a);
  Matcher two = one;
  for (int i = 0; i < 100'000; i++, step++) {
    const Command c = flow.next();
    a.clear(), b.clear();
    one.apply(c, a), two.apply(c, b);
    CHECK(a == b);
  }
  CHECK(one.resting() > 1000);
  printf("ok   a copy goes on the same\n");
}

// A core that is written out and read back is the same to everybody.
struct Out {
  static constexpr bool kReads = false;
  std::string bytes;
  template <class T>
  void operator()(const T& x) {
    static_assert(std::has_unique_object_representations_v<T>);
    bytes.append(reinterpret_cast<const char*>(&x), sizeof x);
  }
};
struct In {
  static constexpr bool kReads = true;
  std::string_view bytes;
  template <class T>
  void operator()(T& x) {
    CHECK(bytes.size() >= sizeof x);
    memcpy(&x, bytes.data(), sizeof x), bytes.remove_prefix(sizeof x);
  }
};
void carried(u64 seed) {
  Matcher one(500);
  Flow flow{{seed * 2654435769 + 1}, 20, 60, 100, true, 40, true};
  std::vector<Event> a, b;
  for (int round = 0; round < 50; round++) {
    for (int i = 0; i < 2000; i++) a.clear(), one.apply(flow.next(), a);
    Out out;
    one.carry(out);
    Matcher two(500);
    In in{out.bytes};
    two.carry(in);
    Out again;
    two.carry(again);
    CHECK(in.bytes.empty() && again.bytes == out.bytes && one.resting() > 100);
    for (u16 who = 0; who < kTraders; who++) CHECK(one.waiting(who) == two.waiting(who));
    for (int i = 0; i < 500; i++, step++) {
      const Command c = flow.next();
      a.clear(), b.clear();
      one.apply(c, a), two.apply(c, b);
      CHECK(a == b);
    }
  }
  printf("ok   a core that was written out and read back goes on the same\n");
}

// Binary, for a checker in another language: each command, how many events, and those.
void trace(u64 commands, u64 seed) {
  Matcher m(400);
  Flow flow{{seed * 2654435769 + 1}, 12, 40, 100, true, 50, true};
  std::vector<Event> out;
  for (u64 i = 0; i < commands; i++) {
    const Command c = flow.next();
    out.clear();
    m.apply(c, out);
    const u32 n = u32(out.size());
    static_assert(std::has_unique_object_representations_v<Event>);
    fwrite(&c, sizeof c, 1, stdout), fwrite(&n, sizeof n, 1, stdout), fwrite(out.data(), sizeof(Event), n, stdout);
  }
}

void speed() {
  for (int mix = 0; mix < 4; mix++) {
    const u32 depth = mix % 2 ? 500'000 : 10'000, width = mix % 2 ? 20'000 : 200;
    const bool quoting = mix >= 2;
    std::vector<Command> commands;
    Random rnd{99};
    // Fill the book first, away from the middle, so it has a realistic size.
    for (u32 i = 0; i < depth; i++) {
      u8 side = u8(i & 1);
      u32 away = u32(rnd.below(width));
      commands.push_back({0, i + 1, 0, 0, Quoting::price(side, away), 1 + u32(rnd.below(100)), 200, Act::Limit, side, 1, kCommandMagic});
    }
    Flow flow{{7}, 100, 200, 100, false};
    Quoting quotes{{7}, width, commands};
    for (int i = 0; i < 4'000'000; i++) {
      commands.push_back(quoting ? quotes.next() : flow.next());
      if (!quoting) commands.back().price = 99'950 + commands.back().price % 200;  // Stay near the middle.
    }
    // Many of these cancel an order that is already gone. Refusing is quick, so
    // it would flatter the result. A refused command changes nothing, so leaving
    // them all out gives the same book and the same trades.
    auto time = [&, start = depth](const char* name) {
      Matcher m;
      std::vector<Event> out;
      out.reserve(1 << 16);
      std::array<u64, 8> kind{};
      std::vector<Command> accepted;
      accepted.reserve(commands.size());
      u64 trades = 0, rejected = 0, events = 0;
      size_t from = start + (commands.size() - start) / 4, slowly = start + (commands.size() - start) * 3 / 4;
      auto run = [&](size_t a, size_t b) {
        for (size_t i = a; i < b; i++) {
          out.clear();
          m.apply(commands[i], out);
          events += out.size();
        }
      };
      run(0, from);  // Warm up.
      u64 before = allocations;
      events = 0;
      i64 t = now_ns();
      run(from, slowly);
      double count = double(slowly - from), seconds = double(now_ns() - t) / 1e9;
      u64 made = events, asked = allocations - before;
      Histogram each;
      for (size_t i = slowly; i < commands.size(); i++) {
        i64 a = now_ns();
        out.clear();
        m.apply(commands[i], out);
        each.add(now_ns() - a);
      }
      size_t resting = m.resting();
      Matcher again;  // Once more, not timed, to say what was in the mix.
      for (size_t i = 0; i < commands.size(); i++) {
        out.clear();
        again.apply(commands[i], out);
        bool ok = out[0].what != What::Rejected;
        if (ok) accepted.push_back(commands[i]);
        if (i < from || i >= slowly) continue;
        kind[size_t(commands[i].act)]++, rejected += !ok;
        for (auto& e : out) trades += e.what == What::Traded && e.maker;
      }
      auto share = [&](u64 n) { return 100 * double(n) / count; };
      printf("{\"flow\":\"%s\",\"commands\":\"%s\",\"resting\":%zu,\"per_second\":%.0f,\"ns_each\":%.1f,\"events_each\":%.2f,\"trades_each\":%.2f,\"allocations\":%llu,\"one_command_ns\":%s,", quoting ? "mostly new orders and cancels" : "much trading", name,
             resting, count / seconds, seconds * 1e9 / count, double(made) / count, double(trades) / count, (unsigned long long)asked, each.json().c_str());
      printf("\"mix_percent\":{\"rejected\":%.1f,\"limit\":%.1f,\"market\":%.1f,\"ioc\":%.1f,\"post_only\":%.1f,\"cancel\":%.1f,\"replace\":%.1f}}\n", share(rejected), share(kind[0]),
             share(kind[1]), share(kind[2]), share(kind[3]), share(kind[4]), share(kind[5]));
      CHECK(asked == 0);
      commands = std::move(accepted);
    };
    time("as sent");
    time("accepted only");
  }
  // The slowest single command there can be: as many trades as one may make, each at its own price.
  Matcher m;
  std::vector<Event> out;
  Histogram each;
  u64 id = 0;
  for (int round = 0; round < 1000; round++) {
    for (u32 i = 0; i < kMaxTrades; i++) out.clear(), m.apply({0, ++id, 0, 0, 1000 + i * 100, 1, 1, Act::Limit, 1, 1, kCommandMagic}, out);
    out.clear();
    i64 a = now_ns();
    m.apply({0, id, 0, 0, 0, kMaxTrades, 2, Act::Market, 0, 1, kCommandMagic}, out);
    each.add(now_ns() - a);
  }
  printf("{\"commands\":\"%u trades each\",\"one_command_ns\":%s}\n", kMaxTrades, each.json().c_str());
}
}  // namespace

int main(int argc, char** argv) {
  if (argc > 1 && std::string(argv[1]) == "speed") return speed(), 0;
  if (argc > 3 && std::string(argv[1]) == "trace") return trace(strtoull(argv[2], nullptr, 10), strtoull(argv[3], nullptr, 10)), 0;
  u64 millions = argc > 1 ? strtoull(argv[1], nullptr, 10) : 4, seed = argc > 2 ? strtoull(argv[2], nullptr, 10) : 1;
  by_hand();
  huge_orders(seed);
  chosen_ids(16), chosen_ids(0);
  carried(seed), copied(seed), in_pieces(seed);
  full_house();
  compare(millions * 500'000, seed, 1024, 8, 24);          // Busy and tight, few traders: many own-order meetings.
  compare(millions * 300'000, seed + 1, 24, 40, 60);       // A book that is often full.
  compare(millions * 200'000, seed + 2, 1024, 200, 3000);  // Wide: prices on several pages.
  compare(millions * 100'000, seed + 3, 1024, 40, 60, 1, true);        // Prices anywhere at all, in one stock.
  compare(millions * 100'000, seed + 4, 1024, 40, 60, 5, true);        // And in a few.
  compare(millions * 100'000, seed + 5, 1024, 40, 24, 64);             // Many quiet stocks.
  compare(millions * 100'000, seed + 6, 60, 40, 24, 10'000, true);     // More stocks than orders, and the room they share is full.
  return 0;
}
