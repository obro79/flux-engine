// The live state: every book from both recorders, and the best way to trade.
//
// Everything here is a pure function of how far each log has been read, and of the
// fees. An answer says both, so a replay can check any one the live engine ever gave.
#pragma once
#include <memory>
#include <numeric>

#include "book.hpp"

namespace flux {
// What each exchange takes for a trade, in millionths of the money: 2600 is 0.26%.
// In the order of `Venue`. Always less than all of it.
using Fees = std::array<u32, kVenues>;
inline constexpr i64 kMillion = 1'000'000;

// Reads "6000,2600,3000,2000". A slip here would make every cost wrong, so anything that does not fit is an error.
inline Fees read_fees(const std::string& text) {
  Fees f{};
  int end = 0;
  const int n = sscanf(text.c_str(), "%6u,%6u,%6u,%6u%n", &f[0], &f[1], &f[2], &f[3], &end);
  if (n != 4 || text[size_t(end)] || *std::max_element(f.begin(), f.end()) >= kMillion)
    throw std::runtime_error("the fees \"" + text + "\" are not four whole numbers under a million, like 6000,2600,3000,2000 for coinbase, kraken, bitstamp, bitfinex");
  return f;
}

struct Quote {
  u64 pos[2];               // How much of log A and log B this answer used. Zero for a log that was given up on.
  u32 head[2];              // The header CRC of those two records. A log can lose its end, and then other records get their numbers.
  i64 bid, ask;             // Best single prices across venues, before fees. Zero if none.
  i64 buy_cost, sell_cost;  // What the asset's standard order costs or brings in all, after fees, in hundred-millionths of a dollar.
  i64 buy_filled, sell_filled;
  u8 bid_venue, ask_venue, asset, venues;
  u8 from[kVenues];  // 0 log A, 1 log B, 2 unavailable
  Fees fee;          // The fees counted in the two costs.
  bool operator==(const Quote&) const = default;
};
static_assert(sizeof(Quote) == 96);

struct Side {
  std::array<Book, kStreams> book;
  u64 seq = 0, bad = 0, updates = 0;
  u32 head = 0;  // The header CRC of record `seq`.
  i64 last = 0;  // Arrival time of the newest record, ticks included.
  i64 boot = 0;  // Which start of the machine that time belongs to.
  bool ended = false;
};

// Kraken's checksum only proves ten levels. The rest of its book could hide a
// lost update, so it is not used to price anything.
inline constexpr std::array<size_t, kVenues> kProven{25, 10, 25, 25};
inline constexpr i64 kStale = 1'000'000'000;
// One market can hang while the rest tick. Over 14 recorded minutes no healthy
// one was silent for more than 15 s, which is Bitfinex's own heartbeat.
inline constexpr i64 kSilent = 30'000'000'000;
// Both recorders hear the same message within a few milliseconds. This far apart
// means one of them missed it.
inline constexpr i64 kApart = 250'000'000;

// Work is shared out by whole assets, because one answer needs all four of an
// asset's venues. These are percentages of the engine's time, measured on 14
// minutes of real messages. BTC alone is 22, so no split can beat 100 / 22 = 4.5x.
inline constexpr std::array<int, kAssets> kLoad{22, 14, 9, 10, 8, 6, 8, 3, 6, 5, 7, 3};
inline constexpr u32 kEveryAsset = (1u << kAssets) - 1;

// One bit per asset for each worker. Heaviest asset first, always to whoever
// has the least so far. The split never changes an answer, only who gives it.
inline std::vector<u32> split(size_t workers) {
  std::vector<u32> mine(workers);
  std::vector<int> load(workers);
  std::array<size_t, kAssets> order;
  std::iota(order.begin(), order.end(), size_t(0));
  std::stable_sort(order.begin(), order.end(), [](size_t a, size_t b) { return kLoad[a] > kLoad[b]; });
  for (size_t asset : order) {
    size_t w = size_t(std::min_element(load.begin(), load.end()) - load.begin());
    mine[w] |= 1u << asset;
    load[w] += kLoad[asset];
  }
  return mine;
}

class State {
 public:
  std::array<Side, 2> side;

  // Returns the asset that changed, or -1. `bad` reports a book that just broke.
  // A null payload is another worker's. It moves the position and the clock, so
  // every worker's answers name the same positions, and changes no book.
  int apply(int s, const Rec& r, const char* payload, bool* bad = nullptr) {
    Side& x = side[size_t(s)];
    x.seq = r.seq, x.head = r.head;
    x.last = r.t;
    if (!payload) return -1;
    if (r.kind == Open || r.kind == Close) {
      if (r.stream == kAll) {
        if (r.sent) x.boot = r.sent;
        for (auto& b : x.book) reset(b);
        return kAssets;  // All of them.
      }
      if (r.stream >= kStreams) return -1;
      reset(x.book[r.stream]);
      return r.stream % kAssets;
    }
    if (r.kind == End) x.ended = true;
    if ((r.kind != Frame && r.kind != Snapshot) || r.stream >= kStreams) return -1;
    Book& b = x.book[r.stream];
    b.heard = r.t;
    Result result = flux::apply(b, r, payload);
    if (result == Result::Ignored) return -1;
    if (result == Result::Bad) {
      x.bad++;
      if (bad) *bad = true;
    } else {
      x.updates++;
    }
    return r.stream % kAssets;
  }

  // Moves some assets' books here from another state, with the position they are
  // at. Counts move too, so adding up every worker's never counts one twice.
  void take(State& from, size_t s, u32 mine) {
    Side &x = side[s], &y = from.side[s];
    for (size_t i = 0; i < kStreams; i++)
      if (mine >> (i % kAssets) & 1) x.book[i] = std::move(y.book[i]);
    x.seq = y.seq, x.head = y.head, x.last = y.last, x.boot = y.boot, x.ended = y.ended;
    x.bad += std::exchange(y.bad, 0), x.updates += std::exchange(y.updates, 0);
  }

  bool usable(size_t s, size_t stream) const {
    const Side &x = side[s], &y = side[1 - s];
    const Book& b = x.book[stream];
    // The clock starts again with the machine, so times only compare within one
    // start of it. A copy the other has outlived by a restart is dead.
    if (!b.valid || x.boot < y.boot) return false;
    const i64 now = x.boot > y.boot ? x.last : std::max(x.last, y.last);
    return now - x.last <= kStale && now - b.heard <= kSilent;
  }
  // Both recorders carry the same feed. Use whichever copy is further along by
  // the exchange's own clock, so a slow copy can never pull prices backwards.
  // Bitfinex sends no time, so its stamps tie. Then leave a copy that missed
  // something. One that is late but still moving cannot be told apart.
  int pick(int stream) const {
    const size_t i = size_t(stream);
    const Book &a = side[0].book[i], &b = side[1].book[i];
    const bool ga = usable(0, i), gb = usable(1, i);
    if (ga && gb) return a.stamp != b.stamp ? b.stamp > a.stamp : b.heard - a.heard > kApart;
    return ga ? 0 : gb ? 1 : 2;
  }

  Quote quote(int asset, const Fees& fee = {}) const {
    Quote q{};
    q.fee = fee;
    for (size_t s = 0; s < 2; s++) q.pos[s] = side[s].seq, q.head[s] = side[s].head;
    q.asset = u8(asset);
    q.bid_venue = q.ask_venue = 255;
    std::array<const Book*, kVenues> book{};
    for (int v = 0; v < kVenues; v++) {
      int from = pick(v * kAssets + asset);
      q.from[v] = u8(from);
      if (from == 2) continue;
      book[size_t(v)] = &side[size_t(from)].book[size_t(v * kAssets + asset)];
      q.venues++;
      i64 bid = book[size_t(v)]->best(0).price, ask = book[size_t(v)]->best(1).price;
      if (bid > q.bid) q.bid = bid, q.bid_venue = u8(v);
      if (!q.ask || ask < q.ask) q.ask = ask, q.ask_venue = u8(v);
    }
    i64 want = kOrder[size_t(asset)] * kOne;
    route(book, 1, want, q.buy_cost, q.buy_filled, kProven, fee);
    route(book, 0, want, q.sell_cost, q.sell_filled, kProven, fee);
    return q;
  }

  // Take the best remaining price, fee counted in, from any venue until the order is full.
  //
  // Why no other way is cheaper: the fee is a share of the money, so a coin offered at
  // p on venue v costs p * (1 + fee[v]), whatever else is bought. Take any plan that
  // leaves out one coin and buys a dearer one. Swapping the two makes it cheaper, so
  // the cheapest plan is simply the cheapest coins, or all of them if there are too
  // few. The fee does not change which of one venue's prices is best, so a venue can
  // fill it: its best prices first.
  // Selling is the same with 1 - fee, and the most money.
  //
  // A fixed fee for each order breaks this. A coin then has no cost of its own: the
  // first one from a venue brings the whole fee with it, and a swap can add or save
  // one. It would take trying all 16 sets of venues, with this loop inside each. A fee
  // that falls with the size of the order breaks it too.
  static void route(const std::array<const Book*, kVenues>& book, int s, i64 want, i64& cost, i64& filled,
                    const std::array<size_t, kVenues>& depth = kProven, const Fees& fee = {}) {
    std::array<i64, kVenues> times;  // What is paid or kept of each million, with the fee.
    for (size_t v = 0; v < kVenues; v++) times[v] = s ? kMillion + fee[v] : kMillion - fee[v];
    std::array<size_t, kVenues> at{};
    using Wide = unsigned __int128;  // Nothing here is negative. Clang cannot check the signed kind for overflow with gcc's library.
    Wide total = 0;  // In millionths, and only rounded at the end. A price is under 2^63, `times` 2^21 and an order 2^41.
    filled = 0;
    while (filled < want) {
      int pick = -1;
      Wide price = 0;
      for (size_t v = 0; v < kVenues; v++) {
        if (!book[v]) continue;
        auto& levels = book[v]->side[s];
        if (at[v] >= levels.size() || at[v] >= depth[v]) continue;
        const Wide p = Wide(levels[levels.size() - 1 - at[v]].price) * Wide(times[v]);
        if (pick < 0 || (s ? p < price : p > price)) pick = int(v), price = p;
      }
      if (pick < 0) break;
      auto& levels = book[size_t(pick)]->side[s];
      i64 take = std::min(want - filled, levels[levels.size() - 1 - at[size_t(pick)]++].size);
      total += price * Wide(take);
      filled += take;
    }
    cost = i64(std::min<Wide>(total / Wide(kOne * kMillion), LLONG_MAX));  // A nonsense price must not come out as a small cost.
  }

 private:
  static void reset(Book& b) {
    b.valid = false;
    b.next = 0;
    b.stamp = 0;
    b.channel = -1;
    b.side[0].clear();
    b.side[1].clear();
  }
};
}  // namespace flux
