// How fast the matching core is with one stock and with many, and how much memory
// it takes. No network and no log. The orders are made up from a seed.
//
//   build/book_speed a [SEED]      one stock, new prices within 200 ticks, over 500,000 orders spread wider
//   build/book_speed b [SEED]      8,000 stocks, a few busy and most quiet, mostly near the best price
//   build/book_speed c [SEED]      the same with prices anywhere from 1 to the highest allowed
//   build/book_speed worst [SEED]  a full exchange, and commands that trade with 1,000 orders at 1,000 prices
//
// To time the core from before there were stocks on (a), build this file with
// -DONE_STOCK and -I to that src/. "said" is a checksum of all events except for the
// stock: if two cores print the same, they did the same work.
//
// The core never sees a refused command here. Refusing is quick and would flatter it.
// Everything runs three times. A program is interrupted now and then, so for each
// command the quickest of the three counts under "each_ns". "raw_ns" has them all.
// This laptop's clock moves in steps of 42 ns, so a p50 is only "one step" or "two".
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "match.hpp"
#include "memory.hpp"
#include "shared.hpp"
using namespace flux;

namespace {
struct Random {
  u64 s;
  u64 next() {
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return s;
  }
  u64 below(u64 n) { return (next() >> 11) % n; }
};

struct Plan {
  const char* name;
  u32 stocks, waiting, commands;
  // Of 100 commands: how many are of each kind. The rest are orders that trade or go.
  u32 limit, post, cancel, replace;
  enum { Tight, NearBest, Anywhere } prices;
};
constexpr u32 kTimed = 1'500'000;  // The last ones, timed one by one.
constexpr Plan kPlans[]{
    {"a: one stock, within 200 ticks", 1, 500'000, 6'000'000, 40, 10, 25, 15, Plan::Tight},
    {"b: 8,000 stocks, near the best price", 8000, 1'000'000, 6'000'000, 40, 3, 45, 10, Plan::NearBest},
    {"c: 8,000 stocks, prices anywhere", 8000, 1'000'000, 6'000'000, 40, 3, 45, 10, Plan::Anywhere},
};

// Stocks have numbers all over the range, not 1 to 8,000.
#ifdef ONE_STOCK
void put_stock(Command&, u32) {}
u32 stock_of(const Command&) { return 0; }
#else
void put_stock(Command& c, u32 i) { c.stock = u16(1 + 2 * i), c.magic = kCommandMagic; }
u32 stock_of(const Command& c) { return (c.stock - 1u) / 2; }
#endif

// Makes the commands, and runs them through a core to leave out those that are refused
// and to know which orders still wait. An order's id is its place in the list.
struct Maker {
  const Plan& plan;
  Random rnd;
  std::vector<Command> all;
  size_t filled;                    // So many of them came first, to fill the books.
  std::vector<u32> waiting, place;  // Ids that wait, and where in that list each id is, counted from 1.
  std::vector<double> share;        // Up to which part of all commands each stock gets.
  std::vector<u32> middle;
  std::unique_ptr<Matcher> core = std::make_unique<Matcher>();
  std::vector<Event> out;

  Maker(const Plan& p, u64 seed) : plan(p), rnd{seed * 2654435769 + 1}, all(1), place(1) {
    double sum = 0;
    for (u32 i = 0; i < p.stocks; i++) {
      share.push_back(sum += 1.0 / (i + 1));  // The busiest gets twice as much as the second, three times the third, and so on.
      const double far = double(rnd.below(1'000'000)) / 1e6;
      middle.push_back(p.prices == Plan::Tight ? 100'000 : p.prices == Plan::NearBest ? u32(6000 * std::pow(40'000, far)) : kPrices / 2);
    }
    for (auto& s : share) s /= sum;
    while (waiting.size() < p.waiting) add(Act::Limit, true);
    filled = all.size() - 1;
    while (all.size() <= filled + p.commands) {
      const u64 roll = rnd.below(100);
      const u32 post = p.limit + p.post, cancel = post + p.cancel, replace = cancel + p.replace;
      add(roll < p.limit ? Act::Limit : roll < post ? Act::PostOnly : roll < cancel ? Act::Cancel : roll < replace ? Act::Replace : roll % 3 ? Act::Ioc : Act::Market, false);
    }
    all.erase(all.begin());
    core.reset();
  }
  u32 price(u32 stock, u8 side, bool first, bool now) {  // `first`: to fill the book. `now`: to trade at once.
    u32& mid = middle[stock];
    i64 away = 0;
    if (plan.prices == Plan::Tight) {
      away = first ? i64(100 + rnd.below(20'000)) : i64(rnd.below(200)) - 50;
    } else if (plan.prices == Plan::NearBest) {
      if (rnd.below(200) == 0) mid += rnd.below(2) ? 1u : -1u;
      const u64 roll = rnd.below(100);
      away = now ? -3 : i64(rnd.below(roll < 75 ? 10 : roll < 95 ? 100 : 5000));
    } else {
      away = now ? 1 - i64(kPrices / 2) : i64(rnd.below(kPrices / 2 - 1));
    }
    return u32(side ? mid + away : mid - 1 - away);
  }
  void add(Act act, bool first) {
    Command c{};
    c.act = act, c.id = all.size(), c.side = u8(rnd.below(2)), c.qty = 1 + u32(rnd.below(100)), c.trader = u16(1 + rnd.below(kTraders - 1));
    u32 stock = u32(std::upper_bound(share.begin(), share.end() - 1, double(rnd.below(1u << 30)) / (1u << 30)) - share.begin());
    if (first && rnd.below(2)) stock = u32(rnd.below(plan.stocks));  // Quiet stocks have orders too.
    if (act == Act::Cancel || act == Act::Replace) {
      // Half of them are for an order among the newest. The others are for any, which is hard on the processor's cache.
      const u64 n = waiting.size();
      const Command& old = all[waiting[n - 1 - rnd.below(rnd.below(2) ? std::min<u64>(n, 2000) : n)]];
      c.trader = old.trader, c.side = old.side, c.target = old.id, stock = stock_of(old);
    }
    put_stock(c, stock);
    if (act != Act::Cancel) c.price = price(stock, c.side, first, act == Act::Ioc);
    out.clear();
    core->apply(c, out);
    if (out[0].what == What::Rejected) return;
    all.push_back(c), place.push_back(0);
    if (act == Act::Replace) gone(c.target);
    u32 open = act == Act::Cancel ? 0 : c.qty;  // Of the order itself. The last report about it tells.
    for (auto& e : out) {
      if (e.what == What::LevelSet) continue;
      if (e.maker && !e.open) gone(e.order);
      if (!e.maker) open = e.open;
      if (e.what == What::Canceled && act == Act::Cancel) gone(e.order);
    }
    if (open) waiting.push_back(u32(c.id)), place[c.id] = u32(waiting.size());
  }
  void gone(u64 id) {
    const u32 at = place[id], last = waiting.back();
    waiting[at - 1] = last, place[last] = at;
    place[id] = 0;
    waiting.pop_back();
  }
};

u32 checksum(const std::vector<Event>& out, u32 crc) {
  for (auto& e : out) {
    const u64 all[]{e.order, e.request, e.qty, u64(e.price) << 32 | e.open, u64(e.trader) << 32 | u64(e.what) << 24 | u64(e.why) << 16 | u64(e.side) << 8 | u64(e.maker)};
    crc = crc32(all, sizeof all, crc);
  }
  return crc;
}

// Another process makes the commands. This one then has nothing to free before the core
// starts, and what the core adds to its memory can be seen.
struct Made {
  std::vector<Command> all;
  size_t filled = 0;
};
template <class F>
Made elsewhere(F&& make) {
  int fd[2];
  if (pipe(fd)) exit(2);
  const pid_t child = fork();
  FILE* f = fdopen(fd[!child], child ? "r" : "w");
  close(fd[!!child]);
  if (!f || child < 0) exit(2);
  size_t size[2];
  if (!child) {
    const Made m = make();
    size[0] = m.all.size(), size[1] = m.filled;
    fwrite(size, sizeof size, 1, f), fwrite(m.all.data(), sizeof(Command), m.all.size(), f);
    _exit(fclose(f) ? 2 : 0);
  }
  Made m;
  if (fread(size, sizeof size, 1, f) != 1) exit(2);
  m.all.resize(size[0]), m.filled = size[1];
  if (fread(m.all.data(), sizeof(Command), size[0], f) != size[0]) exit(2);
  fclose(f), waitpid(child, nullptr, 0);
  return m;
}

// Runs all three times. The commands before `from` fill the books and warm up, those
// before `timed` are timed together, and the others one by one.
void measure(const char* name, u64 seed, const std::vector<Command>& all, size_t from, size_t timed) {
  std::vector<Event> out;
  out.reserve(1 << 16);
  std::vector<u32> quickest(all.size() - timed, ~0u);
  auto raw = std::make_unique<Histogram>(), each = std::make_unique<Histogram>(), big = std::make_unique<Histogram>();
  double best = 0, cycles = 1e18;
  i64 memory = 0;
  std::string held;
  size_t resting = 0;
  for (int round = 0; round < 3; round++) {
    const i64 before = memory_used();
    auto core = std::make_unique<Matcher>();
    auto run = [&](size_t a, size_t b) {
      for (size_t i = a; i < b; i++) out.clear(), core->apply(all[i], out);
    };
    run(0, from);
    const u64 cycles_before = cycles_used();
    const i64 start = now_ns();
    run(from, timed);
    best = std::max(best, double(timed - from) * 1e9 / double(now_ns() - start));
    cycles = std::min(cycles, double(cycles_used() - cycles_before) / double(timed - from));
    for (size_t i = timed; i < all.size(); i++) {
      const i64 a = now_ns();
      out.clear(), core->apply(all[i], out);
      const i64 took = now_ns() - a;
      raw->add(took), quickest[i - timed] = std::min(quickest[i - timed], u32(std::min<i64>(took, ~0u)));
    }
    if (!round) memory = memory_used() - before;  // The later ones get what the first one freed.
    resting = core->resting();
#ifndef ONE_STOCK
    held = ",\"levels\":" + std::to_string(core->levels()) + ",\"pages\":" + std::to_string(core->pages());
#endif
  }
  // Once more, not timed, to say what was done.
  auto core = std::make_unique<Matcher>();
  u32 crc = 0;
  u64 trades = 0;
  size_t most = 0;
  for (size_t i = 0; i < all.size(); i++) {
    out.clear(), core->apply(all[i], out);
    crc = checksum(out, crc);
    size_t n = 0;
    for (auto& e : out) n += e.what == What::Traded && e.maker;
    trades += n, most = std::max(most, n);
    if (i >= timed) each->add(quickest[i - timed]), n == kMaxTrades ? big->add(quickest[i - timed]) : void();
  }
  printf("{\"flow\":\"%s\",\"seed\":%llu,\"commands\":%zu,\"per_second\":%.0f,\"ns_each\":%.1f,\"cycles_each\":%.0f,\"each_ns\":%s,\"raw_ns\":%s,", name, (unsigned long long)seed, all.size(), best, 1e9 / best, cycles,
         each->json().c_str(), raw->json().c_str());
  if (most == kMaxTrades) printf("\"%u_trades_ns\":%s,", kMaxTrades, big->json().c_str());
  printf("\"memory_mb\":%.1f,\"waiting\":%zu%s,\"trades_each\":%.2f,\"most_trades\":%zu,\"said\":\"%08x\"}\n", double(memory) / (1 << 20), resting, held.c_str(), double(trades) / double(all.size()), most, crc);
  fflush(stdout);
}

#ifndef ONE_STOCK
// A full exchange, filled in no order so that neighbours in a book are far apart in
// memory. A quarter of it are sellers in one stock, at a million prices all over the
// range. The others are at prices that need as many pages as can be. Then one trader buys
// from 1,000 sellers with one command, again and again, with 4,000 other commands between.
Made worst(u64 seed) {
  constexpr u32 kSellers = kMaxOrders / 4, kSides = 2 * (kStocks - 2), kSweeps = 500, kBetween = 4000;
  std::vector<Command> all;
  all.reserve(kMaxOrders + kSweeps * (kBetween + 1));
  auto order = [&](u32 i) {
    const u32 n = u32(i * u64(2'654'435'769) + seed) % kMaxOrders, trader = 1 + n % (kTraders - 2);
    Command c{0, all.size() + 1, 0, 0, 0, 1, u16(trader), Act::Limit, 1, 1, kCommandMagic};
    if (n < kSellers) return c.price = kPrices / 2 + u32(n * u64(2'654'435'769) % (kPrices / 2)), c;
    const u32 m = n - kSellers, k = m / kSides, low = (k & 1) | (k & 2) << 5 | (k & 4) << 10 | (k & 8) << 15;
    c.side = u8(m % 2), c.stock = u16(2 + m % kSides / 2), c.price = (c.side ? kPrices / 2 : 0) + ((1 + k / 16) << 24 | low);
    return c;
  };
  for (u32 i = 0; i < kMaxOrders; i++) all.push_back(order(i));
  Random rnd{seed * 2654435769 + 1};
  for (u32 s = 0; s < kSweeps; s++) {
    all.push_back({0, all.size() + 1, 0, 0, 0, kMaxTrades, kTraders - 1, Act::Market, 0, 1, kCommandMagic});
    for (u32 k = 0; k < kBetween; k += 2) {  // Cancel one of the others and send it again.
      Command& old = all[rnd.below(kMaxOrders)];
      if (old.stock == 1 || old.t) continue;
      const Command again = old;
      old.t = 1;  // Not twice. The core does not look at the time.
      all.push_back({0, all.size() + 1, again.id, 0, 0, 0, again.trader, Act::Cancel, 0, again.stock, kCommandMagic});
      all.push_back(again), all.back().id = all.size();
    }
  }
  return {std::move(all), kMaxOrders};
}
#endif
}  // namespace

// One flow for each run. A second one would use what the first has freed, and its memory would not show.
int main(int argc, char** argv) {
  const std::string which = argc > 1 ? argv[1] : "";
  const u64 seed = argc > 2 ? strtoull(argv[2], nullptr, 10) : 1;
#ifndef ONE_STOCK
  if (which == "worst") {
    const Made m = elsewhere([&] { return worst(seed); });
    return measure("worst: full, and 1,000 trades at 1,000 prices", seed, m.all, m.filled / 2, m.filled), 0;
  }
#endif
  for (auto& plan : kPlans) {
#ifdef ONE_STOCK
    if (plan.stocks > 1) break;
#endif
    if (which.size() != 1 || which[0] != plan.name[0]) continue;
    const Made m = elsewhere([&] {
      Maker maker(plan, seed);
      return Made{std::move(maker.all), maker.filled};
    });
    return measure(plan.name, seed, m.all, m.filled + plan.commands / 4, m.all.size() - kTimed), 0;
  }
  return fprintf(stderr, "a, b, c or worst, and a seed\n"), 2;
}
